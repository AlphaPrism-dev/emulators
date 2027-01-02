"""Focused test of the CP JPEG codec decoder header `a6700-cpjpeg-dec.h` (E9470), no QEMU.

The C header is compiled with the host C compiler and run on JPEG streams that Pillow encodes
(baseline SOF0, standard Huffman tables, 4:2:2 and 4:2:0, with and without restart intervals:
the stream classes the CP header check 0x00526514 accepts).  The reference is Pillow's own
libjpeg(-turbo) decode in YCbCr mode (no colour conversion, JDCT_ISLOW):

* the luma plane must be byte-identical (same integer IDCT);
* the chroma planes are compared after the reference's fancy upsampling, so only a tolerance is
  checked there;
* streams the CP software rejects (progressive, 4:4:4, 16-bit tables, truncated data) must fail.

Generated fixtures live in a temporary directory.  Skips without a C compiler or Pillow.
"""

import io
import random
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path


QEMU_A6700 = Path(__file__).resolve().parents[1]      # emulators/qemu-a6700
HEADER_DIR = QEMU_A6700 / "hw/misc"

try:
    from PIL import Image
except ImportError:  # pragma: no cover - depends on the host
    Image = None

HARNESS = r"""
#include "a6700-cpjpeg-dec.h"
int main(int argc, char **argv)
{
    FILE *f = fopen(argv[1], "rb");
    static unsigned char buf[1 << 24];
    size_t n = fread(buf, 1, sizeof(buf), f);
    CpJpegImage img;
    char err[200];
    FILE *o;

    fclose(f);
    if (cpjpeg_decode(buf, n, atoi(argv[3]), &img, err, sizeof(err))) {
        printf("ERR %s\n", err);
        return 0;
    }
    printf("OK %d %d %d %d %d %d %d\n", img.w, img.h, img.v, img.pw, img.ph, img.cw, img.ch);
    o = fopen(argv[2], "wb");
    fwrite(img.y, 1, (size_t)img.pw * img.ph, o);
    fwrite(img.cb, 1, (size_t)img.cw * img.ch, o);
    fwrite(img.cr, 1, (size_t)img.cw * img.ch, o);
    fclose(o);
    cpjpeg_free(&img);
    return 0;
}
"""


def _picture(w, h, seed, noise=32):
    """Wrapping gradients plus per-pixel noise: busy luma, high-frequency chroma."""
    rnd = random.Random(seed)
    img = Image.new("RGB", (w, h))
    px = img.load()
    for y in range(h):
        for x in range(w):
            px[x, y] = ((x * 7 + y * 3) & 255, (x * y + rnd.randrange(noise or 1)) & 255,
                        (255 - x * 2 + y) & 255)
    return img


def _smooth(w, h):
    """Smooth colour field: the reference's fancy chroma upsampling stays close to native."""
    img = Image.new("RGB", (w, h))
    px = img.load()
    for y in range(h):
        for x in range(w):
            px[x, y] = (min(255, x * 3), min(255, y * 3), min(255, 40 + (x + y)))
    return img


@unittest.skipUnless(Image is not None, "Pillow not installed")
@unittest.skipUnless(shutil.which("cc"), "no C compiler")
class CpJpegDecoderTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        tdir = Path(cls.tmp.name)
        (tdir / "h.c").write_text(HARNESS)
        cls.exe = tdir / ("h.exe" if sys.platform == "win32" else "h")
        # MinGW checks printf-style attributes against the MSVC runtime, which has no %zu;
        # the header is built by QEMU with a C99 runtime, so only the format check is relaxed there.
        mingw = ["-D__USE_MINGW_ANSI_STDIO=1", "-Wno-format"] if sys.platform == "win32" else []
        subprocess.run(["cc", "-O2", "-Wall", "-Werror", *mingw, "-I", str(HEADER_DIR),
                        str(tdir / "h.c"), "-o", str(cls.exe)], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def decode(self, data, rate=1):
        tdir = Path(self.tmp.name)
        src, out = tdir / "in.jpg", tdir / "out.bin"
        src.write_bytes(data)
        res = subprocess.run([str(self.exe), str(src), str(out), str(rate)], check=True,
                             capture_output=True, text=True).stdout.split()
        if res[0] != "OK":
            return None, " ".join(res[1:])
        w, h, v, pw, ph, cw, ch = map(int, res[1:])
        raw = out.read_bytes()
        y = raw[:pw * ph]
        cb = raw[pw * ph:pw * ph + cw * ch]
        cr = raw[pw * ph + cw * ch:]
        return dict(w=w, h=h, v=v, pw=pw, ph=ph, cw=cw, ch=ch, y=y, cb=cb, cr=cr), None

    def check_against_pillow(self, data, v, chroma_tol=None):
        got, err = self.decode(data)
        self.assertIsNone(err)
        ref = Image.open(io.BytesIO(data))
        ref.draft("YCbCr", ref.size)
        self.assertEqual(ref.mode, "YCbCr")
        w, h = ref.size
        self.assertEqual((got["w"], got["h"], got["v"]), (w, h, v))
        ry, rcb, rcr = (band.tobytes() for band in ref.split())
        for row in range(h):
            self.assertEqual(got["y"][row * got["pw"]:row * got["pw"] + w], ry[row * w:(row + 1) * w],
                             f"luma row {row}")
        if chroma_tol is None:
            return
        # chroma: the reference is upsampled (fancy), ours is native; compare per 2x(v) cell means
        for name, plane, refp in (("cb", got["cb"], rcb), ("cr", got["cr"], rcr)):
            diffs = []
            for cy in range(h // v):
                for cx in range(w // 2):
                    cell = [refp[(cy * v + dy) * w + cx * 2 + dx] for dy in range(v) for dx in (0, 1)]
                    diffs.append(abs(plane[cy * got["cw"] + cx] - sum(cell) / len(cell)))
            self.assertLess(sum(diffs) / len(diffs), chroma_tol, name)

    def test_422_and_420_match_pillow(self):
        for sub, v in ((1, 1), (2, 2)):          # Pillow subsampling 1 = 4:2:2, 2 = 4:2:0
            for (w, h) in ((64, 32), (61, 37)):
                with self.subTest(sub=sub, size=(w, h)):
                    buf = io.BytesIO()
                    _picture(w, h, w * h).save(buf, "JPEG", quality=85, subsampling=sub)
                    self.check_against_pillow(buf.getvalue(), v)
                    smooth = io.BytesIO()
                    _smooth(w, h).save(smooth, "JPEG", quality=95, subsampling=sub)
                    self.check_against_pillow(smooth.getvalue(), v, chroma_tol=1.0)

    def test_restart_interval(self):
        buf = io.BytesIO()
        _picture(80, 48, 7).save(buf, "JPEG", quality=90, subsampling=2, restart_marker_blocks=1)
        self.assertIn(b"\xff\xdd", buf.getvalue())
        self.check_against_pillow(buf.getvalue(), 2)

    def test_scaled_decode(self):
        buf = io.BytesIO()
        _smooth(64, 64).save(buf, "JPEG", quality=95, subsampling=1)
        data = buf.getvalue()
        for rate in (2, 4, 8):
            with self.subTest(rate=rate):
                got, err = self.decode(data, rate)
                self.assertIsNone(err)
                self.assertEqual((got["pw"], got["ph"], got["cw"]), (64 // rate, 64 // rate, 32 // rate))
                ref = Image.open(io.BytesIO(data))
                ref.draft("YCbCr", (64 // rate, 64 // rate))
                ry = ref.split()[0].tobytes()
                self.assertEqual(len(ry), len(got["y"]))
                self.assertLess(sum(abs(a - b) for a, b in zip(ry, got["y"])) / len(ry), 2.0)

    def test_rejected_streams(self):
        pic = _picture(32, 32, 3)
        cases = {}
        for name, kw in (("progressive", dict(progressive=True, subsampling=2)),
                         ("444", dict(subsampling=0))):
            buf = io.BytesIO()
            pic.save(buf, "JPEG", quality=80, **kw)
            cases[name] = buf.getvalue()
        buf = io.BytesIO()
        pic.save(buf, "JPEG", quality=80, subsampling=2)
        good = buf.getvalue()
        cases["truncated"] = good[:len(good) // 2]
        cases["no-soi"] = good[2:]
        gray = io.BytesIO()
        pic.convert("L").save(gray, "JPEG", quality=80)
        cases["grayscale"] = gray.getvalue()
        for name, data in cases.items():
            with self.subTest(name=name):
                got, err = self.decode(data)
                self.assertIsNone(got)
                self.assertTrue(err)


if __name__ == "__main__":
    unittest.main()

"""Focused test of the still development pixel math `a6700-develop.h`, no QEMU.

The C header is compiled with the host C compiler and fed flat raw patches; the packed 4:2:2 output line is unpacked
and compared with the patch colour.  Skips without a C compiler.
"""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

HEADER_DIR = Path(__file__).resolve().parents[1] / "hw/misc"

HARNESS = r"""
#include <stdio.h>
#include <stdlib.h>
#include "a6700-develop.h"
int main(int argc, char **argv)
{
    static uint16_t raw[2 * 128];
    static uint8_t level[3][1024], line[256];
    unsigned r = a6700_sensor_raw(atoi(argv[1]), 0), g = a6700_sensor_raw(atoi(argv[2]), 1),
             b = a6700_sensor_raw(atoi(argv[3]), 2), deep = atoi(argv[4]);

    for (unsigned x = 0; x < 128; x += 2) {
        raw[x] = r; raw[x + 1] = g; raw[128 + x] = g; raw[128 + x + 1] = b;
    }
    a6700_develop_levels(level);
    a6700_develop_line(raw, 128, level, 0, 8, 8, 8, deep, line);
    fwrite(line, 1, deep ? 20 : 16, stdout);
    return 0;
}
"""


@unittest.skipUnless(shutil.which("cc"), "no C compiler")
class DevelopLine(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        src = Path(cls.tmp.name) / "h.c"
        src.write_text(HARNESS)
        cls.exe = Path(cls.tmp.name) / "h"
        subprocess.run(["cc", "-Wall", "-Werror", "-I", str(HEADER_DIR), str(src), "-o", str(cls.exe)], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_line(self, rgb, deep):
        args = [str(v) for v in (*rgb, int(deep))]
        return subprocess.run([str(self.exe), *args], check=True, capture_output=True).stdout

    def test_colours_8_and_10_bit(self):
        hi, lo = 255, 0
        cases = {  # scene RGB through the sensor's colour response: (Y, Cb, Cr) of BT.601 full range
            (hi, lo, lo): (77, 85, 255),
            (lo, lo, hi): (29, 255, 107),
            (hi, hi, hi): (255, 128, 128),
            (lo, lo, lo): (0, 128, 128),
        }
        for rgb, (y, cb, cr) in cases.items():
            with self.subTest(rgb=rgb):
                out = self.run_line(rgb, False)
                for got, want in zip(out[:4], (cb, y, cr, y)):
                    self.assertAlmostEqual(got, want, delta=2)
                v = int.from_bytes(self.run_line(rgb, True)[:5], "little")
                for i, want in enumerate((cb, y, cr, y)):
                    self.assertAlmostEqual(((v >> (10 * i)) & 1023) / 4, want, delta=2)


if __name__ == "__main__":
    unittest.main()

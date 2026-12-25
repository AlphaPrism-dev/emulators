"""Round trip of the CP still frame's compressed raw encoder (hw/misc/a6700-arw2.h).

The C header is compiled with the host C compiler; the decoder below is written separately from the file format
description, so the test checks the bytes against the format, not the encoder against itself.
Skips without a C compiler.
"""
import random
import shutil
import struct
import subprocess
import tempfile
import unittest
from pathlib import Path

HEADER = Path(__file__).resolve().parents[1] / "hw" / "misc" / "a6700-arw2.h"

MAIN = r"""
#include <stdio.h>
#include "a6700-arw2.h"
int main(int argc, char **argv)
{
    static uint16_t code_of[16384], pix[6272], curve[4096];
    static uint8_t out[6272];

    if (argc > 1) {             /* decode 16-byte blocks */
        uint8_t in[16];

        a6700_arw2_curve(curve);
        while (fread(in, 1, 16, stdin) == 16) {
            uint16_t two[32] = { 0 };

            a6700_arw2_unblock(in, two, curve);
            fwrite(two, 2, 32, stdout);
        }
        return 0;
    }
    a6700_arw2_table(code_of);
    while (fread(pix, 2, 6272, stdin) == 6272) {
        a6700_arw2_line(pix, 6272, out, code_of);
        fwrite(out, 1, 6272, stdout);
    }
    return 0;
}
"""


def curve():
    points = [0] + [p >> 2 for p in (8000, 10400, 12900, 14100)] + [4095]
    table = [0]
    for seg in range(5):
        for _ in range(points[seg + 1] - points[seg]):
            table.append(table[-1] + (1 << seg))
    return table


def decode_line(data, table):
    out = [0] * len(data)
    for span in range(0, len(data), 32):
        for phase in (0, 1):
            word = int.from_bytes(data[span + 16 * phase:span + 16 * phase + 16], "little")
            big, small = word & 0x7FF, word >> 11 & 0x7FF
            ibig, ismall = word >> 22 & 15, word >> 26 & 15
            shift = next((s for s in range(4) if (128 << s) > big - small), 4)
            bit = 30
            for i in range(16):
                if i == ibig:
                    code = big
                elif i == ismall:
                    code = small
                else:
                    code = min(((word >> bit & 127) << shift) + small, 0x7FF)
                    bit += 7
                out[span + phase + 2 * i] = table[2 * code]
    return out


@unittest.skipUnless(shutil.which("cc"), "no C compiler")
class Arw2(unittest.TestCase):
    def test_round_trip(self):
        rng = random.Random(1)
        lines = [[512] * 6272, [16383] * 6272, [(512, 16383)[x // 40 & 1] for x in range(6272)],
                 [rng.randrange(16384) for _ in range(6272)], [2000 + rng.randrange(64) for _ in range(6272)]]
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp, "main.c")
            src.write_text(MAIN)
            exe = Path(tmp, "enc")
            subprocess.run(["cc", "-O1", "-Wall", "-Werror", "-I", str(HEADER.parent), str(src), "-o", str(exe)],
                           check=True)
            raw = b"".join(struct.pack("<6272H", *line) for line in lines)
            out = subprocess.run([str(exe)], input=raw, stdout=subprocess.PIPE, check=True).stdout
            # an all-zero block and one of equal codes, both with imax == imin: only 14 deltas fit
            word = 700 | 700 << 11 | 3 << 22 | 3 << 26
            flat = subprocess.run([str(exe), "-d"], input=bytes(16) + word.to_bytes(16, "little"),
                                  stdout=subprocess.PIPE, check=True).stdout
        table = curve()
        self.assertEqual(struct.unpack("<64H", flat)[0::2], (0,) * 16 + (table[1400],) * 16)
        self.assertEqual(len(out), 6272 * len(lines))
        for n, line in enumerate(lines):
            got = decode_line(out[n * 6272:(n + 1) * 6272], table)
            for span in range(0, 6272, 32):
                for phase in (0, 1):
                    want = line[span + phase:span + 32:2]
                    have = got[span + phase:span + 32:2]
                    # one delta step of the block, in samples of the steepest curve segment used, plus the curve's own
                    step = 16 * (2 << max(0, (max(want) - min(want)).bit_length() - 8))
                    worst = max(abs(a - b) for a, b in zip(want, have))
                    self.assertLessEqual(worst, min(step, 1100), (n, span, phase, want, have))
        for n in (0, 1):
            self.assertLessEqual(max(abs(a - b) for a, b in zip(lines[n], decode_line(out[n * 6272:(n + 1) * 6272],
                                                                                       table))), 16)


if __name__ == "__main__":
    unittest.main()

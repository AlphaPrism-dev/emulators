"""[stand-in] the simulated power pack of the Darwin model: the link framing of a register read.

No QEMU, camera or firmware image. The block between ``test-block-begin/end: darwin-batsim`` in
``hw/arm/sony-a6700-darwin.c`` is compiled with the host C compiler and fed the characters of two request windows built
like the firmware's frames. Skipped when no C compiler is found.
"""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

SRC = (Path(__file__).resolve().parents[1] / "hw/arm/sony-a6700-darwin.c").read_text(encoding="utf-8")

HARNESS = r"""
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
@BODY@
int main(void)
{
    static DwBatSim s;
    unsigned tdr;

    while (scanf("%x", &tdr) == 1) {
        printf("%02x\n", batsim_char(&s, (uint8_t)tdr));
    }
    return 0;
}
"""


def window(msg):
    """TDR bytes of one request window: inverted marker/data pairs, the empty check slot and eight zeros."""
    line = [b for byte in (*msg, 0) for b in (0x80, byte)] + [0] * 8
    return [b ^ 0xFF for b in line]


@unittest.skipUnless(shutil.which("cc"), "no C compiler")
class BatSimTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        body = SRC.split("test-block-begin: darwin-batsim */")[1].split("/* test-block-end: darwin-batsim")[0]
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        src = Path(cls.tmp.name) / "h.c"
        src.write_text(HARNESS.replace("@BODY@", body), encoding="utf-8")
        cls.exe = Path(cls.tmp.name) / "h"
        subprocess.run(["cc", "-std=gnu11", "-Wall", "-Werror", "-o", str(cls.exe), str(src)], check=True)

    def run_windows(self, *msgs):
        tdr = [b for m in msgs for b in window(m)]
        out = subprocess.run([str(self.exe)], input=" ".join(f"{b:x}" for b in tdr), capture_output=True, text=True,
                             check=True).stdout.split()
        got, at = [], 0
        for m in msgs:
            n = len(window(m))
            got.append([int(v, 16) for v in out[at:at + n]])
            at += n
        return got

    def test_reply_to_a_read_goes_out_in_the_next_window(self):
        read = (0x30, 0x04, 0x11, 0x00)
        first, second = self.run_windows(read, read)
        self.assertEqual(set(first), {0xFF})
        msg = second[1:10:2]
        self.assertEqual(msg[:4], [0x3C, 0x04, 0x11, 80])
        nibbles = sum((b >> 4) + (b & 0xF) for b in msg[:4])
        self.assertEqual(msg[4] & 0x7F, (0x04 ^ (nibbles + 4)) & 0x7F)
        self.assertEqual([b & 0x7F for b in second[2:9:2]], [0, 0, 0, 0])

    def test_idle_message_is_answered_with_an_idle_message(self):
        first, second = self.run_windows((0, 0, 0), (0, 0, 0))
        self.assertEqual(set(first), {0xFF})
        self.assertEqual(second[1:8:2], [0, 0, 0, 0x92])        # check of an all-zero message (0x12D3E)

    def test_block_read_returns_consecutive_registers(self):
        read = (0x3C, 0x0E, 0x12, 0, 0)                         # group 1, registers 0x0E and 0x0F
        _, second = self.run_windows(read, read)
        self.assertEqual(second[1:10:2][:5], [0x3C, 0x0E, 0x12, 800 & 0xFF, 800 >> 8])


if __name__ == "__main__":
    unittest.main()

"""[stand-in] the simulated power pack of the Darwin model: its answer inside the camera's message.

No QEMU, camera or firmware image. The block between ``test-block-begin/end: darwin-batsim`` in
``hw/arm/sony-a6700-darwin.c`` is compiled with the host C compiler and fed the characters of request windows built like
the firmware's frames; the received characters are read back like the firmware's parser does. The scrambling table here
is made up. Skipped when no C compiler is found.
"""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

SRC = (Path(__file__).resolve().parents[1] / "hw/arm/sony-a6700-darwin.c").read_text(encoding="utf-8")

TABLE = [0x11, 0x22, 0x44, 0x88, 0x15, 0x2A, 0x3F, 0x07, 0x70, 0x5B, 0x66, 0x99, 0x01]     # test data only

HARNESS = r"""
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
@BODY@
int main(void)
{
    static const uint8_t tab[] = { @TABLE@ };
    static DwBatSim s;
    unsigned tdr;

    while (scanf("%x", &tdr) == 1) {
        printf("%02x\n", batsim_char(&s, (uint8_t)tdr, tab));
    }
    return 0;
}
"""


class Camera:
    """The sending and reading side: scrambles b0..b2 (all bytes of a 0xCC message), reads every byte descrambled."""

    def __init__(self):
        self.on, self.idx, self.step = False, 0, 0

    def key(self, i):
        return TABLE[(self.idx + i * self.step) % 13] if self.on else 0

    def window(self, msg):
        if not any(msg):
            self.on = False
        scrambled = len(msg) if msg[0] == 0xCC else 3
        wire = [b ^ (self.key(i) if i < scrambled else 0) for i, b in enumerate(msg)]
        line = [c for byte in (*wire, 0) for c in (0x80, byte)] + [0] * 8
        return [c ^ 0xFF for c in line]

    def read(self, msg, rx):
        n = len(msg) - 3
        assert all(b & 0x7F == 0 for b in rx[0:2 * (n + 4):2])
        got = [b ^ self.key(i) for i, b in enumerate(rx[1:2 * (n + 4):2])]
        if self.on:
            self.idx = (self.idx + (n + 4) * self.step) % 13
        if msg[0] == 0x5C:
            self.on, self.idx, self.step = True, got[1] >> 4, got[1] & 0xF
        return got


def check_ok(m):
    n = len(m) - 4
    if n:
        exp = m[1] ^ ((sum((b >> 4) + (b & 0xF) for b in m[:n + 3]) + 4) & 0xFF)
    else:
        exp = ((m[1] + 0x1F) & 0x70) | ((m[1] ^ (m[2] + m[0] + 2)) & 0x0F)
    return bool(m[-1] & 0x80) and m[-1] & 0x7F == exp & 0x7F


@unittest.skipUnless(shutil.which("cc"), "no C compiler")
class BatSimTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        body = SRC.split("test-block-begin: darwin-batsim */")[1].split("/* test-block-end: darwin-batsim")[0]
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        src = Path(cls.tmp.name) / "h.c"
        src.write_text(HARNESS.replace("@BODY@", body).replace("@TABLE@", ",".join(map(str, TABLE))),
                       encoding="utf-8")
        cls.exe = Path(cls.tmp.name) / "h"
        subprocess.run(["cc", "-std=gnu11", "-Wall", "-Werror", "-o", str(cls.exe), str(src)], check=True)

    def exchange(self, *msgs):
        """One window per message; the replies the camera reads. The camera's state runs in step with the pack's."""
        cam, windows, states = Camera(), [], []
        for msg in msgs:
            windows.append(cam.window(msg))
            states.append((cam.on, cam.idx, cam.step))
            n = len(msg) - 3
            if cam.on:
                cam.idx = (cam.idx + (n + 4) * cam.step) % 13
            if msg[0] == 0x5C:
                cam.on, cam.idx, cam.step = True, msg[1] >> 4, msg[1] & 0xF
        out = subprocess.run([str(self.exe)], input=" ".join(f"{c:x}" for w in windows for c in w),
                             capture_output=True, text=True, check=True).stdout.split()
        rx, at, replies = [int(v, 16) for v in out], 0, []
        for msg, window, state in zip(msgs, windows, states):
            cam.on, cam.idx, cam.step = state
            replies.append(cam.read(msg, rx[at:at + len(window)]))
            at += len(window)
        return replies

    def test_read_is_answered_in_its_own_window(self):
        reply, = self.exchange((0x30, 0x04, 0x11, 0))
        self.assertEqual(reply[:4], [0x3C, 0x04, 0x11, 80])
        self.assertTrue(check_ok(reply))

    def test_messages_after_the_seed_are_scrambled(self):
        _, seed, block, write = self.exchange((0, 0, 0), (0x5C, 0x53, 0), (0x3C, 0x0E, 0x12, 0, 0),
                                              (0xCC, 0x36, 0x16, 1, 2, 3, 4, 5, 6))
        self.assertEqual(seed[:3], [0x5C, 0x53, 0])
        self.assertEqual(block[:5], [0x3C, 0x0E, 0x12, 800 & 0xFF, 800 >> 8])
        self.assertEqual(write[:9], [0xCC, 0x36, 0x16, 1, 2, 3, 4, 5, 6])
        self.assertTrue(check_ok(seed) and check_ok(block) and check_ok(write))


if __name__ == "__main__":
    unittest.main()

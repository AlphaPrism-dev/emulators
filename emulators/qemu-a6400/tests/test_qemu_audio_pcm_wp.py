#!/usr/bin/env python3
"""qtest: the CXD90045 PCM ring write pointer advances continuously at 48 kHz.

av-cam's AIP driver reads channel 0's write pointer (+0x1014, address of the
last 32-bit word written; the position reply at 0x63d64448 returns WP + 3)
once per video frame and builds 0x1800-byte audio pins from it.  The model
used to move WP in 1920-byte steps every 10 ms of virtual time; the per-frame
increments were then 5760 or 7680 bytes instead of 6400, and in about half of
the movie starts the pin stream stopped for one ring period
(0x10E000 / 192000 B/s = 5.76 s) and the clip was not written.

Checks (no firmware boot; -M sony-a6400,audio-io=on, channel 0 programmed the
way av-cam does it: base, size, init, ctl30 = 0x7c, apply, start):
  Q.start_wp       right after START, WP = base (unchanged contract)
  Q.one_ms         1 ms after START, WP = base + 48 * 4 - 4
  Q.frame_steps    30 frame periods of 1/30 s after the first: every increment
                   is 6400 +- 4 B (the 10 ms model gave 5760 / 7680)
  Q.pcm_written    the word at WP holds PCM (non-zero 440 Hz sine sample)
  Q.wrap           a 4 KiB ring wraps: WP = base + (frames * 4 - 4) % size

Run from the repository root:
  A6400_QEMU_DIR=~/sony-a6400-qemu-11.1.3 python3 -m unittest \\
      emulators/qemu-a6400/tests/test_qemu_audio_pcm_wp.py -q
"""
import os
import select
import subprocess
import time
import unittest
from pathlib import Path

QEMU = Path(os.environ.get("A6400_QEMU_DIR",
                           str(Path.home() / "sony-a6400-qemu-11.1.3"))) / "build/qemu-system-arm"
AIP = 0xF3420000
CH0 = AIP + 0x1000
RING = 0x3E842400          # ring base av-cam uses for movie capture
RING_SIZE = 0x0010E000
FRAME_NS = 1000000000 // 30


class Qtest:
    def __init__(self, machine):
        self.proc = subprocess.Popen(
            [str(QEMU), "-M", machine, "-accel", "qtest", "-display", "none",
             "-monitor", "none", "-serial", "none", "-net", "none", "-qtest", "stdio"],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, bufsize=0)
        self.buf = b""

    def cmd(self, line):
        self.proc.stdin.write(line.encode() + b"\n")
        deadline = time.monotonic() + 20
        while b"\n" not in self.buf:
            left = deadline - time.monotonic()
            if left <= 0 or not select.select([self.proc.stdout], [], [], left)[0]:
                raise RuntimeError("qtest timeout: " + line)
            chunk = os.read(self.proc.stdout.fileno(), 4096)
            if not chunk:
                raise RuntimeError("QEMU exited: " + self.proc.stderr.read().decode(errors="replace"))
            self.buf += chunk
        reply, self.buf = self.buf.split(b"\n", 1)
        reply = reply.decode()
        if not reply.startswith("OK"):
            raise RuntimeError(line + ": " + reply)
        return reply

    def writel(self, addr, val):
        self.cmd("writel %#x %#x" % (addr, val))

    def readl(self, addr):
        return int(self.cmd("readl %#x" % addr).split()[1], 16)

    def step(self, ns):
        self.cmd("clock_step %d" % ns)

    def start_ch0(self, base, size):
        self.writel(CH0 + 0x00, base)
        self.writel(CH0 + 0x04, size)
        self.writel(CH0 + 0x0C, base)
        self.writel(CH0 + 0x30, 0x7C)
        self.writel(CH0 + 0x2C, 1)
        self.writel(CH0 + 0x38, 1)

    def wp(self):
        return self.readl(CH0 + 0x14)

    def close(self):
        self.proc.kill()
        self.proc.wait(5)


@unittest.skipUnless(QEMU.is_file(), "built qemu-system-arm not found (set A6400_QEMU_DIR)")
class AudioPcmWritePointer(unittest.TestCase):
    def setUp(self):
        self.q = Qtest("sony-a6400,audio-io=on")

    def tearDown(self):
        self.q.close()

    def test_start_and_one_ms(self):
        self.q.start_ch0(RING, RING_SIZE)
        self.assertEqual(self.q.wp(), RING)
        self.q.step(1000000)
        self.assertEqual(self.q.wp(), RING + 48 * 4 - 4)

    def test_frame_steps_and_pcm(self):
        self.q.start_ch0(RING, RING_SIZE)
        self.q.step(FRAME_NS)
        prev = self.q.wp()
        steps = []
        for _ in range(30):
            self.q.step(FRAME_NS)
            cur = self.q.wp()
            steps.append((cur - prev) % RING_SIZE)
            prev = cur
        for inc in steps:
            self.assertLessEqual(abs(inc - 6400), 4, "per-frame WP increments %s" % steps)
        self.assertNotEqual(self.q.readl(prev), 0, "no PCM at the write pointer")

    def test_wrap(self):
        size = 0x1000
        self.q.start_ch0(RING, size)
        self.q.step(50000000)
        frames = 50000000 * 48000 // 1000000000
        self.assertEqual(self.q.wp(), RING + (frames * 4 - 4) % size)


if __name__ == "__main__":
    unittest.main()

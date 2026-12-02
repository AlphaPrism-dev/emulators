#!/usr/bin/env python3
"""qtest: opt-in IIF1 generator model (cxd90045-campig.iif1-model=on).

IIF1 (0xF3121000) is the second bank of the IIF window at 0xF3120000: av-cam drives IIF0 and
IIF1 through the same register accessors (0x63cc2c34..0x63cc2fae). 4K and 120p recording use
IIF1. Before each frame, av-cam's CamCore start (0x63cbb498, vtable +0x14 -> 0x63cc2f64 ->
0x63cc2e60) reads IIF1 +0x410 bit 0 (SGC3 run/busy) and fails with 0x208 while it is set. With
plain storage the bit stays 1 after the first one-shot start, so every 4K frame fails.

Checks (no firmware boot):
  D.default     iif1-model off: IIF1 is plain storage (+0x410 bit 0 stays set)
  O.oneshot     on: a one-shot start (+0x410 = 1) reads busy, then idle after one raster
                (capped at 5 ms, as IIF0's SGC3)
  O.repeat      on: with the repeat bit (+0x410 = 0x101) the bit stays set
  O.disable     on: clearing the enable (+0x400 = 0) clears the run bit at once
  O.sgc12       on: SGC1/SGC2 one-shot starts (+0x210/+0x310) complete the same way
  I.iif0        IIF0 (+0x000 bank) reads the same with the option on and off

Run from the repository root:
  A6400_QEMU_DIR=~/sony-a6400-qemu-11.1.3 python3 -m unittest \\
      emulators/qemu-a6400/tests/test_qemu_iif1_model.py -q
"""
import os
import select
import subprocess
import time
import unittest
from pathlib import Path

QEMU = Path(os.environ.get("A6400_QEMU_DIR",
                           str(Path.home() / "sony-a6400-qemu-11.1.3"))) / "build/qemu-system-arm"
IIF0 = 0xF3120000
IIF1 = 0xF3121000
MS = 1_000_000


class Qtest:
    def __init__(self, extra):
        self.proc = subprocess.Popen(
            [str(QEMU), "-M", "sony-a6400,movie-codec-hle=on,still-capture=on,liveview-source=bars", *extra,
             "-accel", "qtest", "-display", "none", "-monitor", "none", "-serial", "none",
             "-net", "none", "-qtest", "stdio", "-qtest-log", "/dev/null"],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, bufsize=0)
        self.buf = b""

    def cmd(self, line):
        self.proc.stdin.write(line.encode() + b"\n")
        deadline = time.monotonic() + 30
        while True:
            while b"\n" in self.buf:
                out, self.buf = self.buf.split(b"\n", 1)
                out = out.decode()
                if out.startswith("IRQ"):
                    continue
                if not out.startswith("OK"):
                    raise RuntimeError(f"{line}: {out}")
                return out
            left = deadline - time.monotonic()
            if left <= 0 or not select.select([self.proc.stdout], [], [], left)[0]:
                raise RuntimeError("qtest timeout: " + line)
            chunk = os.read(self.proc.stdout.fileno(), 1 << 16)
            if not chunk:
                raise RuntimeError("QEMU exited: " + self.proc.stderr.read().decode(errors="replace"))
            self.buf += chunk

    def writel(self, addr, val):
        self.cmd(f"writel {addr:#x} {val:#x}")

    def readl(self, addr):
        return int(self.cmd(f"readl {addr:#x}").split()[1], 16)

    def step(self, ns):
        self.cmd(f"clock_step {ns}")

    def close(self):
        self.proc.kill()
        self.proc.wait(5)
        for f in (self.proc.stdin, self.proc.stdout, self.proc.stderr):
            f.close()


@unittest.skipUnless(QEMU.exists(), f"{QEMU} not built")
class Iif1ModelTest(unittest.TestCase):
    def q(self, on):
        q = Qtest(["-global", "cxd90045-campig.iif1-model=on"] if on else [])
        self.addCleanup(q.close)
        return q

    def arm(self, q, base, gen):
        # av-cam order per frame (stock 4K run): enable, VH word, one-shot start
        q.writel(base + gen * 0x100 + 0x200, 1)
        q.writel(base + gen * 0x100 + 0x220, 0x03370D72)

    def test_default_plain_storage(self):
        q = self.q(False)
        self.arm(q, IIF1, 2)
        q.writel(IIF1 + 0x410, 1)
        q.step(10 * MS)
        self.assertEqual(q.readl(IIF1 + 0x410) & 1, 1)
        q.writel(IIF1 + 0x400, 0)
        self.assertEqual(q.readl(IIF1 + 0x410) & 1, 1)

    def test_oneshot_completes(self):
        q = self.q(True)
        self.arm(q, IIF1, 2)
        q.writel(IIF1 + 0x410, 1)
        self.assertEqual(q.readl(IIF1 + 0x410) & 1, 1)
        q.step(4 * MS)
        self.assertEqual(q.readl(IIF1 + 0x410) & 1, 1)
        q.step(2 * MS)
        self.assertEqual(q.readl(IIF1 + 0x410) & 1, 0)
        self.assertEqual(q.readl(IIF1 + 0x418), 0x3FFF3FFF)

    def test_repeat_stays_busy(self):
        q = self.q(True)
        self.arm(q, IIF1, 2)
        q.writel(IIF1 + 0x410, 0x101)
        q.step(20 * MS)
        self.assertEqual(q.readl(IIF1 + 0x410) & 1, 1)

    def test_disable_clears(self):
        q = self.q(True)
        self.arm(q, IIF1, 2)
        q.writel(IIF1 + 0x410, 0x101)
        q.writel(IIF1 + 0x400, 0)
        self.assertEqual(q.readl(IIF1 + 0x410) & 1, 0)

    def test_sgc1_sgc2_oneshot(self):
        q = self.q(True)
        for gen in (0, 1):
            self.arm(q, IIF1, gen)
            q.writel(IIF1 + 0x210 + gen * 0x100, 1)
        q.step(6 * MS)
        self.assertEqual(q.readl(IIF1 + 0x210) & 1, 0)
        self.assertEqual(q.readl(IIF1 + 0x310) & 1, 0)

    def test_iif0_unchanged(self):
        seq = [(0x400, 1), (0x420, 0x03370D72), (0x410, 1)]
        got = []
        for on in (False, True):
            q = self.q(on)
            vals = []
            for off, v in seq:
                q.writel(IIF0 + off, v)
                vals.append(q.readl(IIF0 + 0x410))
            q.step(6 * MS)
            vals += [q.readl(IIF0 + 0x410), q.readl(IIF0 + 0x418)]
            got.append(vals)
        self.assertEqual(got[0], got[1])


if __name__ == "__main__":
    unittest.main()

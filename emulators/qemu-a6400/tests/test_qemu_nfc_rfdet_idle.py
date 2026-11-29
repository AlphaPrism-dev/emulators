#!/usr/bin/env python3
"""qtest: opt-in nfc-rfdet-idle=on holds the NFC RF-detect input P0.6 high.

nfc.ko reads the RFDET pin named by Backup 0xF904DC/DD (P0.6 in every
ILCE-6400 2.00 Backup) with gpio_get_data_bit(); 0 means a reader field is
present.  With no NFC chip modelled, a 0 makes the driver start a transfer
nobody answers and BUG at nfc_event.c:319 about 30 s later.  The option sets
the idle level (1, no phone); the default machine must stay unchanged.

Checks (no firmware boot, GPIO port 0 input data register 0xF2910010):
  Q.default     -M sony-a6400 reads P0.6 = 0 (default unchanged)
  Q.idle_high   -M sony-a6400,nfc-rfdet-idle=on reads P0.6 = 1
  Q.only_bit6   the two reads differ in bit 6 only
  S.run_sh      run.sh passes nfc-rfdet-idle=on only for NFC_RFDET_IDLE=1

Run from the repository root:
  A6400_QEMU_DIR=~/sony-a6400-qemu-11.1.3 python3 -m unittest \\
      emulators/qemu-a6400/tests/test_qemu_nfc_rfdet_idle.py -q
"""
import os
import re
import select
import subprocess
import time
import unittest
from pathlib import Path

QEMU = Path(os.environ.get("A6400_QEMU_DIR",
                           str(Path.home() / "sony-a6400-qemu-11.1.3"))) / "build/qemu-system-arm"
RUN_SH = Path("emulators/qemu-a6400/run.sh")
GPIO_P0_DATA = 0xF2910010
RFDET_BIT = 1 << 6


def read_p0(machine):
    proc = subprocess.Popen(
        [str(QEMU), "-M", machine, "-accel", "qtest", "-display", "none",
         "-monitor", "none", "-serial", "none", "-net", "none", "-qtest", "stdio"],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, bufsize=0)
    try:
        proc.stdin.write(b"readl %#x\n" % GPIO_P0_DATA)
        buf, deadline = b"", time.monotonic() + 20
        while b"\n" not in buf:
            left = deadline - time.monotonic()
            if left <= 0 or not select.select([proc.stdout], [], [], left)[0]:
                raise RuntimeError("qtest timeout for " + machine)
            chunk = os.read(proc.stdout.fileno(), 4096)
            if not chunk:
                raise RuntimeError("QEMU exited for %s: %s" % (
                    machine, proc.stderr.read().decode(errors="replace")))
            buf += chunk
        line = buf.split(b"\n", 1)[0].decode()
        if not line.startswith("OK"):
            raise RuntimeError(machine + ": " + line)
        return int(line.split()[1], 16)
    finally:
        proc.kill()
        proc.wait(5)


@unittest.skipUnless(QEMU.is_file(), "built qemu-system-arm not found (set A6400_QEMU_DIR)")
class NfcRfdetIdleQtest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.default = read_p0("sony-a6400")
        cls.idle = read_p0("sony-a6400,nfc-rfdet-idle=on")

    def test_default_unchanged(self):
        self.assertEqual(self.default & RFDET_BIT, 0, "default must keep P0.6 low")

    def test_idle_high(self):
        self.assertEqual(self.idle & RFDET_BIT, RFDET_BIT, "nfc-rfdet-idle=on must read P0.6 = 1")

    def test_only_bit6(self):
        self.assertEqual(self.default ^ self.idle, RFDET_BIT)


class NfcRfdetIdleRunSh(unittest.TestCase):
    def test_run_sh(self):
        text = RUN_SH.read_text(errors="replace")
        block = re.search(r'if \[\s*"\$\{NFC_RFDET_IDLE:-0\}"\s*=\s*1\s*\];\s*then(.*?)fi',
                          text, re.DOTALL)
        self.assertIsNotNone(block, "run.sh NFC_RFDET_IDLE=1 branch not found")
        self.assertIn("nfc-rfdet-idle=on", block.group(1))
        self.assertEqual(text.count("nfc-rfdet-idle=on"), 1, "only the opt-in branch may enable it")


if __name__ == "__main__":
    unittest.main()

#!/usr/bin/env python3
"""qtest: the CXD90045 XDMAC follows the descriptor chain linked from channel +0x14.

av-cam's movie writer moves the stream from its staging buffer (filled by the PL330 from
the IMOLA ES ring) into the 4 MiB card-write buffer with XDMAC0 channel 1, one job per
256 KiB unit of that buffer.  The channel registers (+0x00 TBC = count - 1, +0x04 SSA,
+0x08 DSA, +0x0C SAC, +0x10 DAC) hold the first segment; +0x14 holds the address of a
32-byte descriptor with bit 0 set, and each descriptor repeats that block
(TBC, SSA, DSA, SAC, DAC, link) for the next segment, link 0 ending the chain.  The
segments of one job are contiguous in the destination and end exactly at the next 256 KiB
unit, so the chain is part of the job.  The model used to copy the first segment only:
every access unit that started inside a unit was left zero in the card buffer, and a
QEMU clip decoded its IDR pictures only.

Checks (no firmware boot; channel 1 programmed the way av-cam does it):
  X.capture      the first job of a captured stock movie run (E0804: TBC 0x1972D,
                 SSA 0x87000021, DSA 0x240078C0, two descriptors) fills its unit
                 0x240078C0..0x240478C0 completely, byte-exact
  X.unchained    link 0: only the register segment is copied (behaviour kept)
  X.end          the byte after the last segment of a chain is not written
  X.loop         a descriptor that links to itself stops at the chain bound; the job
                 ends with the model's error status (DSD 0x1), not 0x8, and QEMU stays
                 responsive
  X.readfail     a segment whose source is unassigned space: status 0x1, the
                 destination keeps its old bytes and the chain stops there
  X.writefail    a segment whose destination is unassigned space: status 0x1, the
                 next descriptor's segment is not copied
  X.baddesc      a link to an unreadable descriptor: the register segment is copied,
                 status 0x1
  X.normal       a complete job still ends with 0x8

Run from the repository root:
  A6400_QEMU_DIR=~/sony-a6400-qemu-11.1.3 python3 -m unittest \\
      emulators/qemu-a6400/tests/test_qemu_xdmac_chain.py -q
"""
import os
import select
import struct
import subprocess
import time
import unittest
from pathlib import Path

QEMU = Path(os.environ.get("A6400_QEMU_DIR",
                           str(Path.home() / "sony-a6400-qemu-11.1.3"))) / "build/qemu-system-arm"
XDMAC0 = 0xF0000000
CH1 = XDMAC0 + 0x10 + 1 * 0x30
TBC, SSA, DSA, SAC, DAC, DCC, DES, DPC, DSD = (CH1 + o for o in range(0, 0x24, 4))
AVCAM_SAC = 0x00030F00
AVCAM_DES = 0x11108003
AVCAM_DPC = 0x11
DSD_NORMAL = 0x8
DSD_ERROR = 0x1  # model-defined error end (sony_a6400.c XDMAC_DSD_ERROR)
UNASSIGNED = 0x40000000  # no region between ram0 and ram1 on this machine


class Qtest:
    def __init__(self):
        self.proc = subprocess.Popen(
            [str(QEMU), "-M", "sony-a6400", "-accel", "qtest", "-display", "none",
             "-monitor", "none", "-serial", "none", "-net", "none", "-qtest", "stdio",
             "-qtest-log", "/dev/null"],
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

    def write(self, addr, data, chunk=0x8000):
        for off in range(0, len(data), chunk):
            part = data[off:off + chunk]
            self.cmd(f"write {addr + off:#x} {len(part)} 0x{part.hex()}")

    def read(self, addr, size, chunk=0x8000):
        out = b""
        for off in range(0, size, chunk):
            n = min(chunk, size - off)
            out += bytes.fromhex(self.cmd(f"read {addr + off:#x} {n}").split()[1][2:])
        return out

    def fill(self, addr, size, byte):
        self.cmd(f"memset {addr:#x} {size} {byte:#x}")

    def close(self):
        self.proc.kill()
        self.proc.wait(5)
        for f in (self.proc.stdin, self.proc.stdout, self.proc.stderr):
            f.close()


def pattern(seed, size):
    """Deterministic non-zero bytes, different per segment."""
    out = bytearray(size)
    x = seed & 0xFFFFFFFF
    for i in range(size):
        x = (x * 1103515245 + 12345) & 0xFFFFFFFF
        out[i] = (x >> 16) & 0xFF or 1
    return bytes(out)


def desc(count, src, dst, link):
    return struct.pack("<8I", count - 1, src, dst, AVCAM_SAC, AVCAM_SAC, link, 0, 0)


def kick(q, count, src, dst, link):
    """av-cam's register order for one job (E0804 capture)."""
    q.writel(TBC, count - 1)
    q.writel(SSA, src)
    q.writel(DSA, dst)
    q.writel(SAC, AVCAM_SAC)
    q.writel(DAC, AVCAM_SAC)
    q.writel(DCC, link)
    q.writel(DPC, AVCAM_DPC)
    q.writel(DES, AVCAM_DES)


class XdmacChainTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if not QEMU.is_file():
            raise unittest.SkipTest(f"no QEMU at {QEMU}")

    def setUp(self):
        self.q = Qtest()

    def tearDown(self):
        self.q.close()

    def test_capture_job_fills_its_unit(self):
        q = self.q
        # Captured job: IDR (0x1972E B) + P picture (0x19749 B) + head of the next P (0xD189 B).
        segs = [(0x1972E, 0x87000021, 0x240078C0),
                (0x19749, 0x87019755, 0x24020FEE),
                (0x0D189, 0x87032EA4, 0x2403A737)]
        data = [pattern(i + 1, n) for i, (n, _, _) in enumerate(segs)]
        for (n, src, _), d in zip(segs, data):
            q.write(src, d)
        q.fill(0x240078C0, 0x40000, 0)
        q.write(0x1BA2E020, desc(*segs[1], 0x1BA2E041))
        q.write(0x1BA2E040, desc(*segs[2], 0))
        kick(q, *segs[0], 0x1BA2E021)
        self.assertEqual(q.readl(DSD), 0x8, "job not reported done")
        unit = q.read(0x240078C0, 0x40000)
        self.assertEqual(sum(n for n, _, _ in segs), 0x40000, "capture no longer one 256 KiB unit")
        off = 0
        for i, ((n, _, _), d) in enumerate(zip(segs, data)):
            self.assertEqual(unit[off:off + n], d, f"segment {i} not copied (offset {off:#x})")
            off += n

    def test_unchained_copies_register_segment_only(self):
        q = self.q
        src, dst = 0x90000000, 0x91000000
        q.write(src, pattern(7, 0x3000))
        q.fill(dst, 0x3000, 0)
        kick(q, 0x1000, src, dst, 0)
        out = q.read(dst, 0x3000)
        self.assertEqual(out[:0x1000], pattern(7, 0x3000)[:0x1000])
        self.assertEqual(out[0x1000:], bytes(0x2000))

    def test_chain_end_is_respected(self):
        q = self.q
        src, dst, d0 = 0x90000000, 0x91000000, 0x92000000
        q.write(src, pattern(9, 0x3000))
        q.fill(dst, 0x4000, 0)
        q.write(d0, desc(0x1000, src + 0x1000, dst + 0x1000, d0 + 0x21))
        q.write(d0 + 0x20, desc(0x1000, src + 0x2000, dst + 0x2000, 0))
        kick(q, 0x1000, src, dst, d0 | 1)
        out = q.read(dst, 0x4000)
        self.assertEqual(out[:0x3000], pattern(9, 0x3000))
        self.assertEqual(out[0x3000:], bytes(0x1000), "copied past the last descriptor")

    def test_self_linked_descriptor_terminates(self):
        q = self.q
        src, dst, d0 = 0x90000000, 0x91000000, 0x92000000
        q.write(src, pattern(11, 0x200))
        q.write(d0, desc(0x100, src + 0x100, dst + 0x100, d0 | 1))
        kick(q, 0x100, src, dst, d0 | 1)
        self.assertEqual(q.readl(DSD), DSD_ERROR, "chain cut at the bound reported as normal end")
        self.assertEqual(q.read(dst, 0x200), pattern(11, 0x200))
        q.readl(SSA)  # still responsive

    def test_failed_payload_read_reports_error(self):
        q = self.q
        src, dst, d0 = 0x90000000, 0x91000000, 0x92000000
        q.write(src, pattern(13, 0x1000))
        q.fill(dst, 0x2000, 0xEE)
        q.write(d0, desc(0x1000, src, dst + 0x1000, 0))
        kick(q, 0x1000, UNASSIGNED, dst, d0 | 1)
        self.assertEqual(q.readl(DSD), DSD_ERROR, "unreadable source reported as normal end")
        self.assertEqual(q.read(dst, 0x2000), b"\xEE" * 0x2000,
                         "destination written after a failed read, or chain not stopped")

    def test_failed_payload_write_reports_error(self):
        q = self.q
        src, dst, d0 = 0x90000000, 0x91000000, 0x92000000
        q.write(src, pattern(15, 0x2000))
        q.fill(dst, 0x1000, 0xEE)
        q.write(d0, desc(0x1000, src + 0x1000, dst, 0))
        kick(q, 0x1000, src, UNASSIGNED, d0 | 1)
        self.assertEqual(q.readl(DSD), DSD_ERROR, "unwritable destination reported as normal end")
        self.assertEqual(q.read(dst, 0x1000), b"\xEE" * 0x1000, "chain not stopped after a failed write")

    def test_unreadable_descriptor_reports_error(self):
        q = self.q
        src, dst = 0x90000000, 0x91000000
        q.write(src, pattern(17, 0x1000))
        q.fill(dst, 0x2000, 0xEE)
        kick(q, 0x1000, src, dst, UNASSIGNED | 1)
        self.assertEqual(q.readl(DSD), DSD_ERROR, "unreadable descriptor reported as normal end")
        out = q.read(dst, 0x2000)
        self.assertEqual(out[:0x1000], pattern(17, 0x1000), "register segment not copied")
        self.assertEqual(out[0x1000:], b"\xEE" * 0x1000)

    def test_complete_job_reports_normal_end(self):
        q = self.q
        src, dst = 0x90000000, 0x91000000
        q.write(src, pattern(19, 0x100))
        kick(q, 0x100, src, dst, 0)
        self.assertEqual(q.readl(DSD), DSD_NORMAL)
        self.assertEqual(q.read(dst, 0x100), pattern(19, 0x100))


if __name__ == "__main__":
    unittest.main()

#!/usr/bin/env python3
"""qtest: opt-in IMOLA codec-limits layer (cxd90045-imola.codec-limits=on).

The movie codec model encodes no picture. With codec-limits=on it decodes the ENC_START
parameters av-cam sends (w1 block: width/height; w2 block: av-cam's AVC start message from
+0x88), writes access units whose size follows the requested target bit rate, puts the
requested profile/level/size/frame rate in the SPS, and reports the load against class B/C
references without ever refusing, stopping or altering the recording.

Checks (no firmware boot; the test plays av-cam's side of the mailbox in guest RAM):
  D.default      codec-limits off: a P access unit stays a few bytes (default output unchanged)
  L.stock        stock HD 59.94p 50M start block (captured E0786 run): AU = 50e6/8/59.94 B,
                 SPS level_idc 42, report decodes M/N/Nd 3/30/60 and target/peak/CPB
  L.boost        BitrateBoost-style block (97/99.999744/104 M, level 51, M/N/Nd 1/15/30):
                 AU = 97e6/8/59.94 B, IDR at picture 15, SPS level_idc 51
  L.excess       3840x2160 59.94p at 400 M: class B refs report exceeds=true, yet every picture
                 is accepted (ack status 0) and produced at the requested size
  S.run_sh       run.sh passes the -global options only for CODEC_LIMITS=1 with MOVIE_CODEC_HLE=1

Run from the repository root:
  A6400_QEMU_DIR=~/sony-a6400-qemu-11.1.3 python3 -m unittest \\
      emulators/qemu-a6400/tests/test_qemu_imola_codec_limits.py -q
"""
import json
import os
import re
import select
import struct
import subprocess
import tempfile
import time
import unittest
from pathlib import Path

QEMU = Path(os.environ.get("A6400_QEMU_DIR",
                           str(Path.home() / "sony-a6400-qemu-11.1.3"))) / "build/qemu-system-arm"
RUN_SH = Path("emulators/qemu-a6400/run.sh")

IMOLA = 0xF4000000
PKT = 0x81000000
CMD = [0x81001000, 0x81003000]
RES = [0x81002000, 0x81004000]
BLK1, BLK2 = 0x81005000, 0x81006000
AUG_NONVCL, AUG_VCL = 0x81007000, 0x81007040
ES_BASE, ES_SIZE = 0x90000000, 0x06400000

# Captured in a stock E0786 movie run (HD 59.94p, 50M): ENC_START w1 / w2 blocks.
STOCK_W1 = bytes.fromhex("0100000000000000000000008007000038040000800700000000000200000000")
STOCK_W2 = bytes.fromhex(
    "0101010100000000905f0100030000001e003c00000401642a01000507000001"
    "905f010000c1eb0b06373900048fd003000000000001d20780a903007b010104")


def rate_word(bps, base):
    for scale in range(32):
        v = bps >> (base + scale)
        if (v << (base + scale)) == bps and v - 1 < (1 << 24):
            return ((v - 1) << 8) | scale
    raise ValueError(bps)


def w2_block(m, n, nd, level, target, peak, cpb, nuit=2002, ts=240000):
    b = bytearray(STOCK_W2)
    b[0x0C] = m
    struct.pack_into("<HH", b, 0x10, n, nd)
    b[0x18] = level
    struct.pack_into("<III", b, 0x24, rate_word(target, 6), rate_word(peak, 6), rate_word(cpb, 4))
    struct.pack_into("<H", b, 0x36, nuit)
    struct.pack_into("<I", b, 0x38, ts)
    return bytes(b)


def w1_block(w, h):
    b = bytearray(STOCK_W1)
    struct.pack_into("<III", b, 0x0C, w, h, w)
    return bytes(b)


class Qtest:
    def __init__(self, extra):
        self.proc = subprocess.Popen(
            [str(QEMU), "-M", "sony-a6400,movie-codec-hle=on", *extra, "-accel", "qtest",
             "-display", "none", "-monitor", "none", "-serial", "none", "-net", "none",
             "-qtest", "stdio"],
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

    def write(self, addr, data):
        self.cmd(f"write {addr:#x} {len(data)} 0x{data.hex()}")

    def read(self, addr, size):
        return bytes.fromhex(self.cmd(f"read {addr:#x} {size}").split()[1][2:])

    def close(self):
        self.proc.kill()
        self.proc.wait(5)
        for f in (self.proc.stdin, self.proc.stdout, self.proc.stderr):
            f.close()


class Vcd:
    """Plays av-cam's side of the IMOLA mailbox (packet header at PKT+0xC0)."""

    def __init__(self, q):
        self.q = q
        hdr = bytearray(0x40)
        for core in range(2):
            struct.pack_into("<II", hdr, 0x18 + core * 8, CMD[core], RES[core])
        q.write(PKT + 0xC0, bytes(hdr))
        q.writel(IMOLA + 0x90, PKT)
        q.writel(IMOLA + 0x4204, 0x1F0)
        q.writel(IMOLA + 0x80, 0)
        q.cmd("clock_step 1000000")
        q.readl(IMOLA + 0x4030)

    def send(self, core, op, b4=0, b5=0, pic=0, words=None):
        pkt = bytearray(64)
        pkt[0], pkt[1], pkt[4], pkt[5] = core, op, b4, b5
        struct.pack_into("<H", pkt, 6, pic)
        for i, w in (words or {}).items():
            struct.pack_into("<I", pkt, 8 + 4 * i, w)
        self.q.write(CMD[core], bytes(pkt))
        self.q.writel(IMOLA + 0x4000 + 4 * core, 0x80000000)
        ack = self.q.readl(IMOLA + 0x4020 + 4 * core)
        for _ in range(4):  # drain results so the queue never overflows
            self.q.cmd("clock_step 300000")
            self.q.readl(IMOLA + 0x4030 + 4 * core)
            self.q.writel(IMOLA + 0x4010 + 4 * core, 1)
        return ack

    def create(self):
        return self.send(0, 0x0F, words={0: 0x08700F00, 8: ES_BASE, 9: ES_SIZE})

    def start(self, w1, w2):
        self.q.write(BLK1, w1)
        self.q.write(BLK2, w2)
        return self.send(1, 0x1E, b4=1, words={0: 0x200, 1: BLK1, 2: BLK2})

    def picture(self, pic):
        ack = self.send(1, 0x1F, b4=1, pic=pic, words={1: BLK1, 7: AUG_NONVCL, 8: AUG_VCL})
        nv = self.q.read(AUG_NONVCL, 8)
        v = self.q.read(AUG_VCL, 8)
        nv_off, nv_len = struct.unpack("<II", nv)
        v_off, v_len = struct.unpack("<II", v)
        return ack, nv_off, nv_len, v_off, v_len

    def stop(self):
        return self.send(1, 0x21, b4=1)


def au_bytes(target, fps=240000 / 4004):
    return int(target / 8 / fps + 0.5)


@unittest.skipUnless(QEMU.exists(), f"missing {QEMU}")
class ImolaCodecLimits(unittest.TestCase):
    def run_case(self, w1, w2, pictures, limits=True):
        rep = Path(tempfile.mkdtemp(prefix="imola-cl-")) / "report.jsonl"
        extra = ["-global", "cxd90045-imola.codec-limits=on",
                 "-global", f"cxd90045-imola.codec-report={rep}"] if limits else []
        q = Qtest(extra)
        try:
            vcd = Vcd(q)
            self.assertEqual(vcd.create() & 0xFFFF, 0)
            self.assertEqual(vcd.start(w1, w2) & 0xFFFF, 0)
            pics = [vcd.picture(i) for i in range(pictures)]
            es0 = q.read(ES_BASE + pics[0][1], 8)
            sps = []
            for p in pics:
                head = q.read(ES_BASE + p[1], 8)
                sps.append(head[4] == 0x67 and head)
            self.assertEqual(vcd.stop() & 0xFFFF, 0)
        finally:
            q.close()
        events = [json.loads(x) for x in rep.read_text().splitlines()] if limits else []
        return pics, es0, sps, events

    def test_default_unchanged(self):
        pics, es0, _, _ = self.run_case(STOCK_W1, STOCK_W2, 3, limits=False)
        self.assertEqual(es0[4:8], bytes([0x67, 100, 0, 42]))  # hard-coded HLE SPS
        self.assertLess(pics[1][2] + pics[1][4], 64)            # P picture: a few bytes

    def test_stock_rate_and_report(self):
        pics, es0, sps, ev = self.run_case(STOCK_W1, STOCK_W2, 3)
        self.assertEqual(es0[4:8], bytes([0x67, 100, 0, 42]))
        for _, _, nv_len, _, v_len in pics:
            self.assertEqual(nv_len + v_len, au_bytes(50_000_000))
        start = next(e for e in ev if e["ev"] == "enc_start")
        self.assertEqual((start["width"], start["height"]), (1920, 1080))
        self.assertEqual((start["M"], start["N"], start["Nd"]), (3, 30, 60))
        self.assertEqual((start["target_bps"], start["peak_bps"], start["cpb_bits"]),
                         (50_000_000, 59_998_208, 64_000_000))
        self.assertEqual(start["level_idc"], 42)
        self.assertAlmostEqual(start["fps"], 59.94, places=2)
        self.assertFalse(any(r["exceeds"] for r in start["refs"]))
        self.assertTrue(all(r["class"] in ("B", "C") for r in start["refs"]))
        stop = next(e for e in ev if e["ev"] == "enc_stop")
        self.assertEqual(stop["frames"], 3)
        self.assertEqual(stop["es_bytes"], 3 * au_bytes(50_000_000))

    def test_bitrateboost_short_gop(self):
        w2 = w2_block(1, 15, 30, 51, 97_000_000, 99_999_744, 104_000_000)
        pics, es0, sps, ev = self.run_case(STOCK_W1, w2, 17)
        self.assertEqual(es0[4:8], bytes([0x67, 100, 0, 51]))
        for _, _, nv_len, _, v_len in pics:
            self.assertEqual(nv_len + v_len, au_bytes(97_000_000))
        self.assertEqual([i for i, x in enumerate(sps) if x], [0, 15])
        start = next(e for e in ev if e["ev"] == "enc_start")
        self.assertEqual((start["M"], start["N"], start["Nd"], start["level_idc"]), (1, 15, 30, 51))
        refs = {r["name"]: r for r in start["refs"]}
        self.assertFalse(refs["declared_level_max_nal_br"]["exceeds"])
        self.assertFalse(refs["card_write_peak"]["exceeds"])

    def test_excess_is_reported_never_refused(self):
        w2 = w2_block(3, 30, 60, 51, 400_000_000, 400_000_000, 400_000_000)
        pics, es0, _, ev = self.run_case(w1_block(3840, 2160), w2, 3)
        self.assertEqual(es0[4:8], bytes([0x67, 100, 0, 51]))
        for ack, _, nv_len, _, v_len in pics:
            self.assertEqual(ack & 0xFFFF, 0)
            self.assertEqual(nv_len + v_len, au_bytes(400_000_000))
        start = next(e for e in ev if e["ev"] == "enc_start")
        refs = {r["name"]: r for r in start["refs"]}
        for name in ("declared_level_max_mbps", "declared_level_max_nal_br",
                     "encoder_reference_mbps", "card_write_peak"):
            self.assertTrue(refs[name]["exceeds"], name)
        stop = next(e for e in ev if e["ev"] == "enc_stop")
        self.assertEqual(stop["frames"], 3)


class RunShPlumbing(unittest.TestCase):
    def test_run_sh_options(self):
        text = RUN_SH.read_text()
        self.assertIn('if [ "${CODEC_LIMITS:-0}" = 1 ]; then', text)
        self.assertIn("SA+=(-global cxd90045-imola.codec-limits=on)", text)
        self.assertIn('SA+=(-global "cxd90045-imola.codec-report=$CODEC_REPORT")', text)
        self.assertRegex(text, re.compile(r'CODEC_LIMITS=1 needs MOVIE_CODEC_HLE=1'))


if __name__ == "__main__":
    unittest.main()

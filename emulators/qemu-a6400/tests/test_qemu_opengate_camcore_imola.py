#!/usr/bin/env python3
"""qtest: Open Gate CamPig/CamCore resizer tracking and IMOLA SPS/limit checks.

Verifies:
1. CamPig/CamCore resizer & crop register tracking (+0x00434..+0x00450,
   +0x13014, +0x00F08, +0x00F20..+0x00F3C, +0x150CC..+0x150D8) and
   vertical geometry/wrap-around mismatch detection when in_h > out_h with
   unscaled v_step_q14, while preserving existing defaults.
2. IMOLA (ZIMA_AVC) H.264 SPS encoding for stock (1920x1080, 3840x2160) and
   3:2 Open Gate (1620x1080, 3240x2160) resolutions, plus enforcement of
   8-bit 4:2:0 and even-alignment hardware limits.

Run from the repository root (in WSL or with A6400_QEMU_DIR set):
  A6400_QEMU_DIR=~/sony-a6400-qemu-11.1.3 python3 -m unittest \
      emulators/qemu-a6400/tests/test_qemu_opengate_camcore_imola.py -q
"""
import json
import os
import select
import struct
import subprocess
import tempfile
import time
import unittest
from pathlib import Path

QEMU = Path(os.environ.get("A6400_QEMU_DIR",
                           str(Path.home() / "sony-a6400-qemu-11.1.3"))) / "build/qemu-system-arm"

CAMPIG = 0xF3000000
CAMCORE = 0xF3010000
IMOLA = 0xF4000000
PKT = 0x81000000
CMD = [0x81001000, 0x81003000]
RES = [0x81002000, 0x81004000]
BLK1, BLK2 = 0x81005000, 0x81006000
AUG_NONVCL, AUG_VCL = 0x81007000, 0x81007040
ES_BASE, ES_SIZE = 0x90000000, 0x06400000

STOCK_W1 = bytes.fromhex("0100000000000000000000008007000038040000800700000000000200000000")
STOCK_W2 = bytes.fromhex(
    "0101010100000000905f0100030000001e003c00000401642a01000507000001"
    "905f010000c1eb0b06373900048fd003000000000001d20780a903007b010104")


def w1_block(w, h):
    b = bytearray(STOCK_W1)
    struct.pack_into("<III", b, 0x0C, w, h, w)
    return bytes(b)


def w2_block(level=51, chroma=1, depth=0):
    b = bytearray(STOCK_W2)
    b[0x18] = level
    b[0x19] = chroma
    b[0x1A] = depth
    return bytes(b)


def rbsp_from_nal(nal_bytes):
    """Strip 0x000003 emulation-prevention bytes from an H.264 NAL payload."""
    out = bytearray()
    i = 0
    while i < len(nal_bytes):
        if i + 2 < len(nal_bytes) and nal_bytes[i] == 0 and nal_bytes[i + 1] == 0 and nal_bytes[i + 2] == 3:
            out.extend((0, 0))
            i += 3
        else:
            out.append(nal_bytes[i])
            i += 1
    return bytes(out)


class BitReader:
    def __init__(self, data):
        self.data = data
        self.bit = 0

    def read_bits(self, n):
        v = 0
        for _ in range(n):
            byte_idx = self.bit >> 3
            shift = 7 - (self.bit & 7)
            v = (v << 1) | ((self.data[byte_idx] >> shift) & 1)
            self.bit += 1
        return v

    def read_ue(self):
        zeros = 0
        while self.read_bits(1) == 0:
            zeros += 1
        if zeros == 0:
            return 0
        return ((1 << zeros) - 1) + self.read_bits(zeros)


def parse_sps(avcc_stream):
    """Parse the first length-prefixed SPS NAL from an AVCC access unit."""
    nal_len = struct.unpack(">I", avcc_stream[:4])[0]
    nal = avcc_stream[4:4 + nal_len]
    assert (nal[0] & 0x1F) == 7, f"expected SPS (7), got {nal[0] & 0x1F}"
    br = BitReader(rbsp_from_nal(nal[1:]))
    profile_idc = br.read_bits(8)
    _constraint = br.read_bits(8)
    level_idc = br.read_bits(8)
    _sps_id = br.read_ue()
    chroma_format_idc = 1
    if profile_idc in (100, 110, 122, 244, 44, 83, 86, 118, 128, 138, 139, 134, 135):
        chroma_format_idc = br.read_ue()
        _bit_depth_luma = br.read_ue()
        _bit_depth_chroma = br.read_ue()
        _qpprime = br.read_bits(1)
        seq_scaling = br.read_bits(1)
        assert seq_scaling == 0
    _log2_max_fn = br.read_ue()
    poc_type = br.read_ue()
    assert poc_type == 2
    _max_refs = br.read_ue()
    _gaps = br.read_bits(1)
    pic_width_in_mbs_minus1 = br.read_ue()
    pic_height_in_map_units_minus1 = br.read_ue()
    frame_mbs_only = br.read_bits(1)
    _direct_8x8 = br.read_bits(1)
    frame_cropping_flag = br.read_bits(1)
    crop = (0, 0, 0, 0)
    if frame_cropping_flag:
        crop = (br.read_ue(), br.read_ue(), br.read_ue(), br.read_ue())
    w = (pic_width_in_mbs_minus1 + 1) * 16 - 2 * (crop[0] + crop[1])
    h = (pic_height_in_map_units_minus1 + 1) * 16 - 2 * (crop[2] + crop[3])
    return {
        "profile_idc": profile_idc,
        "level_idc": level_idc,
        "chroma_format_idc": chroma_format_idc,
        "pic_width_in_mbs_minus1": pic_width_in_mbs_minus1,
        "pic_height_in_map_units_minus1": pic_height_in_map_units_minus1,
        "frame_mbs_only": frame_mbs_only,
        "frame_cropping_flag": frame_cropping_flag,
        "crop": crop,
        "width": w,
        "height": h,
    }


class Qtest:
    def __init__(self, extra, log_path):
        self.log_path = Path(log_path)
        self.log_file = open(self.log_path, "wb")
        self.proc = subprocess.Popen(
            [str(QEMU), "-M", "sony-a6400,movie-codec-hle=on", *extra,
             "-accel", "qtest", "-display", "none", "-monitor", "none",
             "-serial", "none", "-net", "none", "-d", "unimp,guest_errors",
             "-qtest", "stdio"],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE,
            stderr=self.log_file, bufsize=0)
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
                raise RuntimeError("QEMU exited")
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
        if self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(5)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait(5)
        for f in (self.proc.stdin, self.proc.stdout, self.log_file):
            f.close()
        return self.log_path.read_text(errors="replace")


class Vcd:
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
        for _ in range(4):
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
        nv_off, nv_len = struct.unpack("<II", nv)
        return ack, nv_off, nv_len

    def stop(self):
        return self.send(1, 0x21, b4=1)


@unittest.skipUnless(QEMU.exists(), f"missing {QEMU}")
class OpenGateCamCoreTests(unittest.TestCase):
    def test_register_tracking_and_wraparound_mismatch(self):
        log_path = Path(tempfile.mkdtemp(prefix="og-camcore-")) / "qemu.log"
        q = Qtest([], log_path)
        try:
            # Ruled Z0 register 0xF3000438 must still read 0 and be tracked.
            q.writel(CAMPIG + 0x0434, 0x00010002)
            q.writel(CAMPIG + 0x0438, (4000 << 16) | 2000)
            self.assertEqual(q.readl(CAMPIG + 0x0438), 0)
            q.writel(CAMPIG + 0x0450, 0x00030004)
            q.writel(CAMPIG + 0x0F08, 0x00000001)
            q.writel(CAMPIG + 0x0F20, (3839 << 16) | 2160)
            q.writel(CAMPIG + 0x0F3C, 0x00000000)
            q.writel(CAMCORE + 0x3014, 0x08700F00)
            q.writel(CAMCORE + 0x50D0, (4000 << 16) | 2000)
            # Unscaled v_step_q14 = 0x4000 (1.0x) with in_h=4000 > out_h=2160 -> mismatch!
            q.writel(CAMCORE + 0x50D8, (0x4000 << 16) | 0x6400)
        finally:
            log = q.close()

        for off in ("0x00434", "0x00438", "0x00450", "0x00f08", "0x00f20", "0x00f3c", "0x03014", "0x050d0", "0x050d8"):
            self.assertIn(f"cxd90045.camcore.rsz:", log)
            self.assertIn(f"off={off}", log)
        self.assertIn("vertical geometry/wrap-around mismatch: in_h=4000 > out_h=2160 with unscaled v_step_q14=0x4000", log)

    def test_scaled_vstep_no_mismatch(self):
        log_path = Path(tempfile.mkdtemp(prefix="og-camcore-ok-")) / "qemu.log"
        q = Qtest([], log_path)
        try:
            q.writel(CAMPIG + 0x0F20, (3839 << 16) | 2160)
            q.writel(CAMCORE + 0x50D0, (4000 << 16) | 2000)
            # Scaled 3:2 Open Gate 4K v_step_q14 = 30340 (0x7684, ~1.8518x).
            q.writel(CAMCORE + 0x50D8, (30340 << 16) | 25600)
        finally:
            log = q.close()

        self.assertNotIn("vertical geometry/wrap-around mismatch", log)


@unittest.skipUnless(QEMU.exists(), f"missing {QEMU}")
class OpenGateImolaSpsTests(unittest.TestCase):
    def run_imola(self, w, h, level=51, chroma=1, depth=0):
        tmp = Path(tempfile.mkdtemp(prefix="og-imola-"))
        rep = tmp / "report.jsonl"
        log_path = tmp / "qemu.log"
        q = Qtest([
            "-global", "cxd90045-imola.codec-limits=on",
            "-global", f"cxd90045-imola.codec-report={rep}",
        ], log_path)
        try:
            vcd = Vcd(q)
            self.assertEqual(vcd.create() & 0xFFFF, 0)
            self.assertEqual(vcd.start(w1_block(w, h), w2_block(level, chroma, depth)) & 0xFFFF, 0)
            ack, nv_off, nv_len = vcd.picture(0)
            self.assertEqual(ack & 0xFFFF, 0)
            nonvcl = q.read(ES_BASE + nv_off, min(nv_len, 256))
            self.assertEqual(vcd.stop() & 0xFFFF, 0)
        finally:
            log = q.close()
        events = [json.loads(line) for line in rep.read_text().splitlines()]
        return nonvcl, events, log

    def test_stock_and_opengate_sps_dimensions(self):
        cases = [
            (1920, 1080, 119, 67, 1, (0, 0, 0, 4)),
            (3840, 2160, 239, 134, 0, (0, 0, 0, 0)),
            (1620, 1080, 101, 67, 1, (0, 6, 0, 4)),
            (3240, 2160, 202, 134, 1, (0, 4, 0, 0)),
        ]
        for w, h, wmb_m1, hmb_m1, crop_flag, crop in cases:
            with self.subTest(res=f"{w}x{h}"):
                nonvcl, events, _ = self.run_imola(w, h)
                sps = parse_sps(nonvcl)
                self.assertEqual(sps["pic_width_in_mbs_minus1"], wmb_m1)
                self.assertEqual(sps["pic_height_in_map_units_minus1"], hmb_m1)
                self.assertEqual(sps["frame_cropping_flag"], crop_flag)
                self.assertEqual(sps["crop"], crop)
                self.assertEqual((sps["width"], sps["height"]), (w, h))
                start = next(e for e in events if e["ev"] == "enc_start")
                self.assertTrue(start["valid"])
                self.assertTrue(start["hw_align_ok"])
                self.assertTrue(start["hw_420_8bit_ok"])

    def test_hardware_limits_enforced(self):
        # Odd width (violates 4:2:0 2-pixel alignment)
        _, ev_odd, log_odd = self.run_imola(1621, 1080)
        start_odd = next(e for e in ev_odd if e["ev"] == "enc_start")
        self.assertFalse(start_odd["valid"])
        self.assertFalse(start_odd["hw_align_ok"])
        self.assertIn("hardware limit violation", log_odd)

        # 4:2:2 chroma (chroma=2 != 1)
        _, ev_422, log_422 = self.run_imola(1620, 1080, chroma=2)
        start_422 = next(e for e in ev_422 if e["ev"] == "enc_start")
        self.assertFalse(start_422["valid"])
        self.assertFalse(start_422["hw_420_8bit_ok"])
        self.assertIn("hardware limit violation", log_422)

        # 10-bit depth (depth=2)
        _, ev_10b, log_10b = self.run_imola(3240, 2160, depth=2)
        start_10b = next(e for e in ev_10b if e["ev"] == "enc_start")
        self.assertFalse(start_10b["valid"])
        self.assertFalse(start_10b["hw_420_8bit_ok"])
        self.assertIn("hardware limit violation", log_10b)


if __name__ == "__main__":
    unittest.main()

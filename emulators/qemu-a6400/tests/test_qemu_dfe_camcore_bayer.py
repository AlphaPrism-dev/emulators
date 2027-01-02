#!/usr/bin/env python3
"""DRAM contracts for RC1 Bayer conversion and the VFX UYVY reduction."""

from __future__ import annotations

import base64
import json
import math
import os
import socket
import struct
import subprocess
import tempfile
import time
import unittest
from pathlib import Path

QEMU_BIN = Path(
    os.environ.get("A6400_QEMU_DIR", str(Path.home() / "sony-a6400-qemu-11.1.3"))
) / "build/qemu-system-arm"

# 24-patch sRGB ColorChecker Classic reference (matching cxd90045_dfe.c)
CC24_RGB = [
    (115, 82, 68), (194, 150, 130), (98, 122, 157), (87, 108, 67), (133, 128, 177), (103, 189, 170),
    (214, 126, 44), (80, 91, 166), (193, 90, 99), (94, 60, 108), (157, 188, 64), (224, 163, 46),
    (56, 61, 150), (70, 148, 73), (175, 54, 60), (231, 199, 31), (187, 86, 149), (8, 133, 161),
    (243, 243, 242), (200, 200, 200), (160, 160, 160), (122, 122, 121), (85, 85, 85), (52, 52, 52),
]


def _encode_p2s_burst(chip_id: int, reg: int, data: bytes) -> bytes:
    return bytes([chip_id, 3 + len(data), chip_id, (reg >> 8) & 0xFF, reg & 0xFF]) + data


def _srgb_to_lab(r: float, g: float, b: float) -> tuple[float, float, float]:
    def _lin(c: float) -> float:
        c /= 255.0
        return c / 12.92 if c <= 0.04045 else ((c + 0.055) / 1.055) ** 2.4

    rl, gl, bl = _lin(r), _lin(g), _lin(b)
    x = (0.4124564 * rl + 0.3575761 * gl + 0.1804375 * bl) / 0.95047
    y = (0.2126729 * rl + 0.7151522 * gl + 0.0721750 * bl) / 1.00000
    z = (0.0193339 * rl + 0.1191920 * gl + 0.9503041 * bl) / 1.08883

    def _f(t: float) -> float:
        return t ** (1.0 / 3.0) if t > 0.008856 else (7.787 * t + 16.0 / 116.0)

    fx, fy, fz = _f(x), _f(y), _f(z)
    return 116.0 * fy - 16.0, 500.0 * (fx - fy), 200.0 * (fy - fz)


def _ciede2000(lab1: tuple[float, float, float], lab2: tuple[float, float, float]) -> float:
    l1, a1, b1 = lab1
    l2, a2, b2 = lab2
    c1 = math.hypot(a1, b1)
    c2 = math.hypot(a2, b2)
    cbar = 0.5 * (c1 + c2)
    g = 0.5 * (1.0 - math.sqrt((cbar**7) / (cbar**7 + 25.0**7)))
    a1p = (1.0 + g) * a1
    a2p = (1.0 + g) * a2
    c1p = math.hypot(a1p, b1)
    c2p = math.hypot(a2p, b2)
    h1p = math.degrees(math.atan2(b1, a1p)) % 360.0 if (b1 or a1p) else 0.0
    h2p = math.degrees(math.atan2(b2, a2p)) % 360.0 if (b2 or a2p) else 0.0
    dlp = l2 - l1
    dcp = c2p - c1p
    if c1p * c2p == 0:
        dhp = 0.0
    elif abs(h2p - h1p) <= 180.0:
        dhp = h2p - h1p
    elif h2p - h1p > 180.0:
        dhp = h2p - h1p - 360.0
    else:
        dhp = h2p - h1p + 360.0
    d_hp = 2.0 * math.sqrt(c1p * c2p) * math.sin(math.radians(dhp / 2.0))
    lp = 0.5 * (l1 + l2)
    cp = 0.5 * (c1p + c2p)
    if c1p * c2p == 0:
        hp = h1p + h2p
    elif abs(h1p - h2p) <= 180.0:
        hp = 0.5 * (h1p + h2p)
    elif h1p + h2p < 360.0:
        hp = 0.5 * (h1p + h2p + 360.0)
    else:
        hp = 0.5 * (h1p + h2p - 360.0)
    t = (
        1.0
        - 0.17 * math.cos(math.radians(hp - 30.0))
        + 0.24 * math.cos(math.radians(2.0 * hp))
        + 0.32 * math.cos(math.radians(3.0 * hp + 6.0))
        - 0.20 * math.cos(math.radians(4.0 * hp - 63.0))
    )
    dtheta = 30.0 * math.exp(-(((hp - 275.0) / 25.0) ** 2))
    rc = 2.0 * math.sqrt((cp**7) / (cp**7 + 25.0**7))
    sl = 1.0 + (0.015 * ((lp - 50.0) ** 2)) / math.sqrt(20.0 + ((lp - 50.0) ** 2))
    sc = 1.0 + 0.045 * cp
    sh = 1.0 + 0.015 * cp * t
    rt = -math.sin(math.radians(2.0 * dtheta)) * rc
    return math.sqrt(
        (dlp / sl) ** 2 + (dcp / sc) ** 2 + (d_hp / sh) ** 2 + rt * (dcp / sc) * (d_hp / sh)
    )


def _uyvy_to_rgb(cb: int, y: int, cr: int) -> tuple[int, int, int]:
    c = y - 16
    d = cb - 128
    e = cr - 128
    r = max(0, min(255, (298 * c + 409 * e + 128) >> 8))
    g = max(0, min(255, (298 * c - 100 * d - 208 * e + 128) >> 8))
    b = max(0, min(255, (298 * c + 516 * d + 128) >> 8))
    return r, g, b


class _Qtest:
    def __init__(self, sock_path: Path) -> None:
        self.sock = socket.socket(socket.AF_UNIX)
        deadline = time.monotonic() + 10.0
        while time.monotonic() < deadline:
            try:
                self.sock.connect(str(sock_path))
                break
            except OSError:
                time.sleep(0.05)
        else:
            raise TimeoutError("qtest socket timeout")
        self.f = self.sock.makefile("rw", encoding="utf-8")

    def cmd(self, line: str) -> str:
        self.f.write(line + "\n")
        self.f.flush()
        return self.f.readline().strip()

    def writel(self, addr: int, val: int) -> None:
        rep = self.cmd(f"writel 0x{addr:x} 0x{val:x}")
        assert rep.startswith("OK"), rep

    def write_mem(self, addr: int, data: bytes) -> None:
        b64 = base64.b64encode(data).decode("ascii")
        rep = self.cmd(f"b64write 0x{addr:x} {len(data)} {b64}")
        assert rep.startswith("OK"), rep

    def step(self, ns: int) -> None:
        rep = self.cmd(f"clock_step {ns}")
        assert rep.startswith("OK"), rep

    def close(self) -> None:
        self.f.close()
        self.sock.close()


@unittest.skipUnless(QEMU_BIN.is_file(), "qemu-system-arm not built")
class TestVfxBox8(unittest.TestCase):
    SRC = 0x15000000
    DST = 0x17001000

    def machine(self, enabled):
        tmp = self.enterContext(tempfile.TemporaryDirectory(prefix="vfx_", dir="/tmp"))
        path = Path(tmp) / "qtest.sock"
        extra = ["-global", "cxd90045-aif.vfx-box8=on"] if enabled else []
        proc = subprocess.Popen(
            [str(QEMU_BIN), "-M", "sony-a6400,peripherals=on,still-capture=on,"
             "dfe-sensor=on,liveview-source=bars",
             "-accel", "qtest", "-display", "none", "-serial", "none",
             "-monitor", "none", "-net", "none", "-qtest",
             f"unix:{path},server=on,wait=off", *extra],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
        )
        self.addCleanup(proc.wait, timeout=5)
        self.addCleanup(proc.kill)
        qt = _Qtest(path)
        qt.sock.settimeout(10)
        self.addCleanup(qt.close)
        # Alternate pairs and groups of eight rows. Padding is not image data.
        for band in range(90):
            tile = bytearray()
            for row in range(8):
                for x in range(80):
                    delta = band % 4 + x % 2 + row
                    for i in range(8):
                        y = (40 if i < 4 else 190) + delta
                        tile.extend((11 + 2*i + delta, y, 112 + 4*i + delta, y + 20))
                tile.extend(b"\xff" * 1280)
            qt.write_mem(self.SRC + band * len(tile), tile)
        return qt

    def transfer(self, qt, base, *, source=SRC, dest=DST, ctrl=1, pitch=3840):
        guard = b"\xe7" * (320 * 90 + 8)
        qt.write_mem(self.DST - 4, guard)
        qt.writel(base + 4, 0x11)
        qt.writel(base + 8, 0xff)
        for ch, addr, active, skip, lines in (
            (0x280, dest, 320, 0, 90), (0x200, source, 2560, pitch - 2560, 720)
        ):
            for i, val in enumerate((addr, active, skip, lines - 1)):
                qt.writel(base + ch + 0x20 + 4*i, val)
            qt.writel(base + ch, ctrl)
        qt.step(2_000_000)
        status = int(qt.cmd(f"readl {base:#x}").split()[1], 0)
        result = qt.cmd(f"b64read {self.DST - 4:#x} {len(guard)}")
        data = base64.b64decode(result.split()[1], validate=True)
        self.assertEqual(len(data), len(guard))
        self.assertEqual(data[:4] + data[-4:], guard[:8])
        return status, data[4:-4]

    def test_both_vfx_engines_average_the_two_luma_footprints_separately(self):
        qt = self.machine(True)
        # Cb = 11 + 7 + 3.5, Cr = 112 + 14 + 3.5. Round ties up.
        # The first four pairs contribute to left Y, the rest to right Y.
        expected = bytes(v + band % 4 + x % 2
                         for band in range(90) for x in range(80)
                         for v in (22, 54, 130, 204))
        for base in (0xF30A1000, 0xF30B1000):
            with self.subTest(base=base):
                self.assertEqual(self.transfer(qt, base), (0x11, expected))
        # A different control word still uses point sampling.
        status, data = self.transfer(qt, 0xF30A1000, ctrl=0x2001)
        self.assertEqual((status, data[:4]), (0x11, bytes((11, 40, 112, 60))))
        # A tightly packed source has a different layout.
        status, data = self.transfer(qt, 0xF30A1000, pitch=2560)
        self.assertEqual((status, data[:4]), (0x11, bytes((11, 40, 112, 60))))

    def test_default_preserves_top_left_pairs(self):
        qt = self.machine(False)
        expected = bytes(v + band % 4 + x % 2
                         for band in range(90) for x in range(80)
                         for v in (11, 40, 112, 60))
        self.assertEqual(self.transfer(qt, 0xF30A1000), (0x11, expected))

    def test_invalid_span_does_not_publish_a_completion(self):
        qt = self.machine(True)
        for params in ({"source": 0}, {"source": 0x3ffff000}, {"dest": 0x3ffff000}):
            with self.subTest(params=params):
                self.assertEqual(self.transfer(qt, 0xF30A1000, **params),
                                 (0, b"\xe7" * (320 * 90)))
                for ch in (0x200, 0x280):
                    qt.writel(0xF30A1000 + ch, 0)


@unittest.skipUnless(QEMU_BIN.is_file(), "qemu-system-arm not built")
class TestRdcW0CamCoreBayerCoupling(unittest.TestCase):
    def test_colorchecker_rdcw0_to_rc1_still_uyvy_ciede2000(self) -> None:
        with tempfile.TemporaryDirectory(prefix="dfe_cc_", dir="/tmp") as tmp:
            qt_sock = Path(tmp) / "qtest.sock"
            qmp_sock = Path(tmp) / "qmp.sock"
            dump_bin = Path(tmp) / "rc1_uyvy.bin"
            proc = subprocess.Popen(
                [
                    str(QEMU_BIN),
                    "-M",
                    "sony-a6400,peripherals=on,still-capture=on,dfe-sensor=on,liveview-source=colorchecker",
                    "-accel",
                    "qtest",
                    "-nographic",
                    "-display",
                    "none",
                    "-qtest",
                    f"unix:{qt_sock},server=on,wait=off",
                    "-qmp",
                    f"unix:{qmp_sock},server=on,wait=off",
                ],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
            try:
                qt = _Qtest(qt_sock)
                qmp = socket.socket(socket.AF_UNIX)
                deadline = time.monotonic() + 10.0
                while time.monotonic() < deadline:
                    try:
                        qmp.connect(str(qmp_sock))
                        break
                    except OSError:
                        time.sleep(0.05)
                qf = qmp.makefile("rw", encoding="utf-8")
                qf.readline()
                qf.write(json.dumps({"execute": "qmp_capabilities"}) + "\n")
                qf.flush()
                qf.readline()

                # 1. Program DFE mailbox, Leo CRG, DfeTop cores, Mode-1 DrvSGC0, SyncSeq
                qt.write_mem(0x10000000, struct.pack("<I", 0xEA00000E))
                qt.writel(0xFC0300F8, 0x10000000 >> 8)
                qt.writel(0xFC0300FC, 1)
                qt.writel(0xFC021024, 0)
                qt.writel(0xFC0A0000, (1 << 8) | (1 << 16) | (1 << 19) | (1 << 24))
                qt.writel(0xFC0A0108, 1)

                qt.writel(0xFC0A1100, 1)
                qt.writel(0xFC0A110C, 1)
                qt.writel(0xFC0A1120, 0x026A0793)
                qt.writel(0xFC0A1124, 0x00000206)
                qt.writel(0xFC0A11A8, 0x026B0001)
                qt.writel(0xFC0A11AC, 0x00110061)
                qt.writel(0xFC0A114C, 4)
                qt.writel(0xFC0A1150, 0x00250005)
                qt.writel(0xFC0A1198, 1 << 16)
                qt.writel(0xFC0A1194, 1 << 16)
                qt.writel(0xFC0A113C, 0)
                qt.writel(0xFC0A112C, 1)
                qt.writel(0xFC0A1130, 0)
                qt.writel(0xFC0A1108, 0)
                qt.writel(0xFC080028, 0x00FFFFFC)
                qt.writel(0xFC0800F4, 0x00012AC8)

                # Send IMX284 stream-on P2S1 burst (0x00B3 = 0x90)
                stream_on = bytes.fromhex("81048108320381048100b39000")
                qt.writel(0xFC0A1110, 1)
                for idx, bval in enumerate(stream_on):
                    qt.writel(0xFC088340 + 4 * idx, bval)
                qt.writel(0xFC08830C, len(stream_on))
                qt.writel(0xFC088E00, 0)
                qt.writel(0xFC088F08, 1)

                # Program standalone RdcW0 for 120x80 14-bit Bayer at 0x12000000
                bayer_pa = 0x12000000
                bw, bh = 120, 80
                qt.writel(0xFC0E1100, 1)
                qt.writel(0xFC0E112C, bw)
                qt.writel(0xFC0E1134, bh)
                qt.writel(0xFC0E1150, bayer_pa)
                qt.writel(0xFC0E1154, bw * 2)
                qt.writel(0xFC0E110C, 0x10E)
                qt.writel(0xFC0E1110, 0x101)

                # Start master SYSV V-clock and advance across 2 V-periods
                qt.writel(0xF3402010, 1)
                qt.writel(0xF3402030, 1)
                qt.step(20_000_000)
                qt.step(20_000_000)

                qf.write(
                    json.dumps(
                        {
                            "execute": "qom-get",
                            "arguments": {"path": "/machine/cxd90045-dfe", "property": "rdcw0-frames"},
                        }
                    )
                    + "\n"
                )
                qf.flush()
                frames_rep = json.loads(qf.readline())
                self.assertGreaterEqual(frames_rep["return"], 1)

                # 2. Program RC1 AIF (0xF3981000) ch0 for 240x80 UYVY (lb=480) at 0x13000000
                uyvy_pa = 0x13000000
                uw, uh = 240, 80
                qt.writel(0xF3981320, uyvy_pa)
                qt.writel(0xF3981324, uw * 2)
                qt.writel(0xF3981328, 0)
                qt.writel(0xF398132C, uh - 1)
                qt.writel(0xF3981008, 0x0100)
                qt.writel(0xF3981300, 1)  # arm ch0
                qt.step(2_000_000)

                # 3. Dump UYVY buffer via QMP pmemsave and check CIEDE2000 across all 24 patches
                qf.write(
                    json.dumps(
                        {
                            "execute": "pmemsave",
                            "arguments": {
                                "val": uyvy_pa,
                                "size": uw * 2 * uh,
                                "filename": str(dump_bin),
                            },
                        }
                    )
                    + "\n"
                )
                qf.flush()
                json.loads(qf.readline())

                raw = dump_bin.read_bytes()
                self.assertEqual(len(raw), uw * 2 * uh)
                max_de = 0.0
                for row in range(4):
                    for col in range(6):
                        sx = int((col + 0.5) * uw / 6) & ~1
                        sy = int((row + 0.5) * uh / 4)
                        off = (sy * uw + sx) * 2
                        cb, yv, cr, _ = raw[off : off + 4]
                        r, g, b = _uyvy_to_rgb(cb, yv, cr)
                        de = _ciede2000(_srgb_to_lab(r, g, b), _srgb_to_lab(*CC24_RGB[row * 6 + col]))
                        max_de = max(max_de, de)
                print("FIRST16:", raw[:16].hex()); self.assertLess(max_de, 3.0, f"ColorChecker max CIEDE2000 too high: {max_de:.2f}")

                qf.write(json.dumps({"execute": "quit"}) + "\n")
                qf.flush()
                qf.readline()
                qt.close()
                qf.close()
                qmp.close()
                try:
                    proc.wait(timeout=15)
                except subprocess.TimeoutExpired:
                    proc.terminate()
                    proc.wait(timeout=5)
            finally:
                if proc.poll() is None:
                    proc.terminate()
                    proc.wait(timeout=5)


if __name__ == "__main__":
    unittest.main()

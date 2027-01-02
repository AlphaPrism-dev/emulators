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
  R.short_ring   stock block, ES ring of 1,024 B: the AU target is capped to 256 B but the IDR
                 (8,332 B) cannot fit; its completion advertises 0 bytes, the report counts it
                 in au_dropped and not in es_bytes; the P pictures are written and published
  R.exact_fit    0.512 Mbit/s block: ring exactly as large as the IDR footprint (NonVCL
                 padded to 64 B + VCL): every AU written and published; one byte smaller:
                 the IDR is dropped, the P pictures still published
  V.rate_words   rate-word boundary vectors (scale 0/15/16/58/64/255, 24-bit value max):
                 C decode == tools.research.qemu_codec_report.decode_rate
  P.uncached     w1/w2 given as uncached 0xA... aliases decode like their 0x8... PA
  P.odd_size     odd width or height: enc_start valid=false (the 4:2:0 crop cannot show it)
  P.sps_fields   1440x1080 at 25 fps: the SPS carries that size (with the crop) and timing
  O.override     a reference set by the operator (ref-card-write-bps, ref-encoder-mbps) is
                 reported as class "operator", not as the class B standard it replaces

Run from the repository root:
  A6400_QEMU_DIR=~/sony-a6400-qemu-11.1.3 python3 -m unittest \\
      emulators/qemu-a6400/tests/test_qemu_imola_codec_limits.py -q
"""
import json
import os
import re
import sys
import select
import shutil
import struct
import subprocess
import tempfile
import time
import unittest
from pathlib import Path
from unittest.mock import patch

QEMU = Path(os.environ.get("A6400_QEMU_DIR",
                           str(Path.home() / "sony-a6400-qemu-11.1.3"))) / "build/qemu-system-arm"
RUN_SH = Path("emulators/qemu-a6400/run.sh")
sys.path.insert(0, str(Path(__file__).resolve().parents[3]))
from tools.research.qemu_codec_report import RATE_BOUNDARY_VECTORS, decode_rate  # noqa: E402

IMOLA = 0xF4000000
PKT = 0x81000000
CMD = [0x81001000, 0x81003000, 0x81200000, 0x81300000]
RES = [0x81002000, 0x81004000, 0x81210000, 0x81310000]
BLK1, BLK2 = 0x81005000, 0x81006000
AUG_NONVCL, AUG_VCL = 0x81007000, 0x81007040
ES_BASE, ES_SIZE = 0x90000000, 0x06400000

VPH = 0xF3440000
VPH_TICK_NS = 1_000_000_000 // 60
# Observed ILCE-6400 mode 4 -> 6 writes, including all three banks.
VPH_24P = {0x108: 0x10, 0x100: 0x21010000, 0x1E4: 0x10002,
           0x15C: 0x1090000, 0x19C: 0x1090000, 0x1EC: 0x1090000}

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
    def __init__(self, extra, machine="sony-a6400,movie-codec-hle=on"):
        self.proc = subprocess.Popen(
            [str(QEMU), "-M", machine, *extra, "-accel", "qtest",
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
        for core in range(4):
            struct.pack_into("<II", hdr, 0x18 + core * 8, CMD[core], RES[core])
        q.write(PKT + 0xC0, bytes(hdr))
        q.writel(IMOLA + 0x90, PKT)
        q.writel(IMOLA + 0x4204, 0x1F0)
        q.writel(IMOLA + 0x80, 0)
        q.cmd("clock_step 1000000")
        q.readl(IMOLA + 0x4030)

    def send(self, core, op, b4=0, b5=0, pic=0, words=None, *, drain=True):
        pkt = bytearray(64)
        pkt[0], pkt[1], pkt[4], pkt[5] = core, op, b4, b5
        struct.pack_into("<H", pkt, 6, pic)
        for i, w in (words or {}).items():
            struct.pack_into("<I", pkt, 8 + 4 * i, w)
        self.q.write(CMD[core], bytes(pkt))
        self.q.writel(IMOLA + 0x4000 + 4 * core, 0x80000000)
        ack = self.q.readl(IMOLA + 0x4020 + 4 * core)
        if not drain:
            return ack
        for _ in range(4):  # drain results so the queue never overflows
            self.q.cmd("clock_step 300000")
            self.q.readl(IMOLA + 0x4030 + 4 * core)
            self.q.writel(IMOLA + 0x4010 + 4 * core, 1)
        return ack

    def create(self, es_size=ES_SIZE, es_base=ES_BASE):
        return self.send(0, 0x0F, words={0: 0x08700F00, 8: es_base, 9: es_size})

    def start(self, w1, w2, alias=0):
        self.q.write(BLK1, w1)
        self.q.write(BLK2, w2)
        return self.send(1, 0x1E, b4=1, words={0: 0x200, 1: BLK1 | alias, 2: BLK2 | alias})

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


def a64(n):
    return (n + 63) & ~63


class Bits:
    """RBSP bit reader (emulation-prevention bytes removed)."""

    def __init__(self, nal):
        self.b = re.sub(b"\x00\x00\x03", b"\x00\x00", nal)
        self.i = 0

    def u(self, n):
        v = 0
        for _ in range(n):
            v = (v << 1) | ((self.b[self.i >> 3] >> (7 - (self.i & 7))) & 1)
            self.i += 1
        return v

    def ue(self):
        z = 0
        while self.u(1) == 0:
            z += 1
        return (1 << z) - 1 + self.u(z)


def parse_sps(nal):
    """Width, height, num_units_in_tick, time_scale of the SPS this model writes."""
    r = Bits(nal[1:])
    profile = r.u(8)
    r.u(16)
    r.ue()
    if profile in (100, 110, 122, 244, 44, 83, 86, 118, 128, 138, 139, 134, 135):
        assert r.ue() == 1  # 4:2:0
        r.ue(), r.ue(), r.u(1)
        assert r.u(1) == 0  # no scaling matrix
    r.ue()
    assert r.ue() == 2  # pic_order_cnt_type
    r.ue(), r.u(1)
    wmb, hmb = r.ue() + 1, r.ue() + 1
    assert r.u(1) == 1  # frame_mbs_only
    r.u(1)
    crop = [r.ue() for _ in range(4)] if r.u(1) else [0, 0, 0, 0]
    assert r.u(1) == 1  # vui
    assert r.u(4) == 0
    assert r.u(1) == 1  # timing_info_present
    nuit, ts = r.u(32), r.u(32)
    return (wmb * 16 - 2 * (crop[0] + crop[1]), hmb * 16 - 2 * (crop[2] + crop[3]), nuit, ts)


@unittest.skipUnless(QEMU.exists(), f"missing {QEMU}")
class ImolaCodecLimits(unittest.TestCase):
    def test_a7c_capture_buffer_boundaries(self):
        regions = (("still-capture", 0x96000000, 0x99C00000),
                   ("movie-codec-hle", 0x90000000, 0x96000000),
                   ("movie-codec-hle", 0xB3800000, 0xB9C00000))
        probes = sorted({address for _, start, end in regions
                         for address in (start - 4, start, end - 4, end)})
        for option in ("still-capture", "movie-codec-hle"):
            with self.subTest(option=option):
                q = Qtest([], machine=f"sony-a7c,{option}=on")
                try:
                    for addr in probes:
                        q.writel(addr, 0x1234ABCD)
                        mapped = addr < 0x90000000 or any(
                            owner == option and start <= addr < end
                            for owner, start, end in regions)
                        self.assertEqual(q.readl(addr), 0x1234ABCD if mapped else 0)
                finally:
                    q.close()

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

    def test_a7c_capture_clock_follows_movie_mode(self):
        self.check_movie_clock("sony-a7c")

    def test_ilce6400_opt_in_capture_clock_follows_movie_mode(self):
        for limits in (False, True):
            with self.subTest(limits=limits):
                self.check_movie_clock("sony-a6400,movie-60p-clock=on", limits)

    def test_ilce6400_clock_keeps_the_first_coded_pts_on_the_audio_origin(self):
        extra = ["-global", "cxd90045-imola.codec-limits=on",
                 "-global", "cxd90045-imola.gop-fidelity=on"]

        def capture(machine, w2):
            q = Qtest(extra, machine + ",movie-codec-hle=on,audio-io=on")
            try:
                vcd = Vcd(q)
                self.assertEqual(vcd.create() & 0xFFFF, 0)
                self.assertEqual(vcd.start(STOCK_W1, w2) & 0xFFFF, 0)
                stamps = []
                for i in range(6):
                    self.assertEqual(vcd.picture(i)[0] & 0xFFFF, 0)
                    vcl = q.read(AUG_VCL + 8, 16)
                    self.assertEqual(vcl, q.read(AUG_NONVCL + 8, 16))
                    hi_p, lo_p, hi_d, lo_d = struct.unpack("<4I", vcl)
                    stamps.append((hi_p << 32 | lo_p, hi_d << 32 | lo_d))
                return stamps
            finally:
                q.close()

        normal = capture("sony-a6400", STOCK_W2)
        aligned = capture("sony-a6400,movie-60p-clock=on", STOCK_W2)
        self.assertEqual(normal[0], (94504, 90000))
        self.assertEqual(aligned[0], (90000, 85496))
        self.assertEqual(aligned, [(p - 4504, d - 4504) for p, d in normal])
        self.assertEqual(normal, capture("sony-a7c", STOCK_W2))
        hd30 = w2_block(3, 30, 60, 42, 50000000, 60000000, 64000000, ts=120000)
        self.assertEqual(capture("sony-a6400", hd30),
                         capture("sony-a6400,movie-60p-clock=on", hd30))

    def test_ilce6400_4k30_timing_checks_the_full_start_shape(self):
        dma = 0xF3421000

        def capture(enabled=True, width=3840, height=2160, tick=4004, slices=8,
                    target=97000000, n=15, nd=30, level=51, chroma=1, depth=0,
                    invalid_restart=False, clock24=False):
            extra = ["-global", "cxd90045-imola.codec-limits=on",
                     "-global", "cxd90045-imola.gop-fidelity=on"]
            if enabled:
                extra += ["-global", "cxd90045-imola.movie-4k30-clock=on"]
            if clock24:
                extra += ["-global", "cxd90045-imola.movie-4k24-clock=on"]
            q = Qtest(extra, "sony-a6400,movie-codec-hle=on,audio-io=on,movie-60p-clock=on")
            try:
                vcd = Vcd(q)
                self.assertEqual(vcd.create() & 0xFFFF, 0)
                block = bytearray(w2_block(3, n, nd, level, target, 99999744, 104000000, nuit=tick))
                block[0x15] = slices
                block[0x19] = chroma
                block[0x1A] = depth
                self.assertEqual(vcd.start(w1_block(width, height), block) & 0xFFFF, 0)
                q.writel(dma, 0x1D008000)
                q.writel(dma + 4, 0x10000)
                q.writel(dma + 0x38, 1)

                def samples():
                    q.cmd("clock_step 1000000")
                    start = q.readl(dma + 0x14)
                    q.cmd("clock_step 20000000")
                    return (q.readl(dma + 0x14) - start) // 4

                before = samples()
                self.assertEqual(vcd.picture(0)[0] & 0xFFFF, 0)
                self.assertEqual(q.read(AUG_VCL + 8, 16), q.read(AUG_NONVCL + 8, 16))
                hi, pts, dhi, dts = struct.unpack("<4I", q.read(AUG_VCL + 8, 16))
                self.assertEqual((hi, dhi), (0, 0))
                self.assertEqual(vcd.stop() & 0xFFFF, 0)
                drain = samples()
                if invalid_restart:
                    # The prior valid 4K profile survives STOP, not a bad START.
                    vcd.send(1, 0x1E, b4=1, words={0: 0x200, 1: 0, 2: BLK2})
                    self.assertEqual(samples(), 960)
                return before, drain, pts, dts
            finally:
                q.close()

        self.assertEqual(capture(invalid_restart=True), (480, 480, 90000, 80991))
        for target in (57000000, 97000000):
            with self.subTest(target=target):
                result = capture(enabled=False, clock24=True, tick=5005, target=target,
                                 n=12, nd=24, invalid_restart=True)
                self.assertEqual(result, (600, 600, 90000, 78739))
        for invalid in (dict(chroma=2), dict(depth=10)):
            with self.subTest(invalid=invalid):
                self.assertEqual(capture(**invalid)[:2], (960, 960))
        for control in (dict(enabled=False), dict(width=1920, height=1080), dict(slices=4),
                        dict(target=57000000), dict(tick=5005), dict(n=12), dict(nd=24),
                        dict(level=52), dict(tick=5005, n=12, nd=24, target=57000000),
                        dict(enabled=False, clock24=True), dict(clock24=True, tick=5005),
                        dict(clock24=True, tick=5005, n=12, nd=24, target=50000000)):
            with self.subTest(control=control):
                samples, drain, pts, dts = capture(**control)
                self.assertEqual((samples, drain, dts), (960, 960, 90000))
                self.assertGreater(pts, dts)

    def test_sysv_field_keeps_bit_zero_and_the_rest_of_the_status_word(self):
        sysv = 0xF3402000
        machine = "sony-a6400,movie-codec-hle=on,audio-io=on,movie-60p-clock=on"
        for phase in (0, 1, 2):
            with self.subTest(phase=phase):
                q = Qtest(["-global", f"cxd90014-vph.sysv-field-phase={phase}"], machine)
                try:
                    q.writel(sysv + 0x10, 1)
                    q.writel(sysv + 0x30, 1)
                    frames = []
                    for i in range(6):
                        value = 0x70000 | ((i // 2) & 1) * 2
                        q.writel(sysv + 0x28, value)
                        q.cmd("clock_step 33367000")
                        count = q.readl(sysv + 0x98)
                        frames.append(count)
                        field = 2 * int((count & 1) == phase - 1) if phase else value & 2
                        self.assertEqual(q.readl(sysv + 0x28), 0x70000 | (count & 1) | field)
                    self.assertEqual(frames, list(range(frames[0], frames[0] + 6)))
                finally:
                    q.close()

    def test_24p_display_cadence_uses_vsync_and_the_programmed_format(self):
        status = VPH + 0x11C
        background = 0xA5F0F0F8
        machine = "sony-a6400,movie-codec-hle=on,audio-io=on,movie-60p-clock=on"
        for enabled in (False, True):
            extra = ["-global", "cxd90014-vph.movie-24p-cadence=on"] if enabled else []
            with self.subTest(enabled=enabled):
                q = Qtest(extra, machine)
                try:
                    q.writel(status, background)
                    for reg, value in VPH_24P.items():
                        q.writel(VPH + reg, value)
                    self.assertEqual(q.readl(status), background)
                    joint = []
                    for tick in range(1, 81):
                        q.cmd(f"clock_step {VPH_TICK_NS - 1}")
                        previous = q.readl(status)
                        q.cmd("clock_step 1")
                        word = q.readl(status)
                        expected = ((tick % 10) << 8) | (tick % 8) if enabled else 0
                        self.assertEqual(word, background | expected)
                        self.assertEqual(q.readl(status), word)
                        self.assertEqual(previous != word, enabled)
                        if word & 0xF07 == 0x907:
                            joint.append(tick)
                    self.assertEqual(joint, [39, 79] if enabled else [])

                    # Preserve stored status bits outside the measured configuration.
                    q.writel(status, background | 0x506)
                    for reg, value in VPH_24P.items():
                        q.cmd(f"clock_step {VPH_TICK_NS}")
                        self.assertEqual(q.readl(status), background | (0x101 if enabled else 0x506))
                        q.writel(VPH + reg, value ^ 1)
                        self.assertEqual(q.readl(status), background | 0x506)
                        q.cmd(f"clock_step {VPH_TICK_NS}")
                        self.assertEqual(q.readl(status), background | 0x506)
                        q.writel(VPH + reg, value)
                        self.assertEqual(q.readl(status), background | (0 if enabled else 0x506))
                finally:
                    q.close()

    @unittest.skipUnless(QEMU.with_name("qemu-img").is_file(), "needs the matching qemu-img")
    def test_24p_display_cadence_restores_an_active_phase_and_clears_an_absent_one(self):
        helpers = Path(__file__).resolve().parents[1] / "tools"
        with patch.object(sys, "path", [str(helpers), *sys.path]):
            from rear_panel import Qmp

        with tempfile.TemporaryDirectory(prefix="vph-", dir="/tmp") as tmp:
            sock = Path(tmp) / "monitor"
            image = Path(tmp) / "test.qcow2"
            subprocess.run([QEMU.with_name("qemu-img"), "create", "-q", "-f", "qcow2",
                            image, "32M"], check=True, timeout=10)
            for first in (True, False):
                q = Qtest(["-global", "cxd90014-vph.movie-24p-cadence=on",
                           "-qmp", f"unix:{sock},server=on,wait=off",
                           "-drive", f"if=none,id=case,file={image},format=qcow2"],
                          "sony-a6400,movie-codec-hle=on,audio-io=on,movie-60p-clock=on")
                try:
                    client = Qmp(sock, q.proc)
                    try:
                        client.socket.settimeout(30)

                        def hmp(command):
                            result = client.command("human-monitor-command", **{"command-line": command})
                            self.assertEqual(result.strip(), "")

                        if first:
                            hmp("savevm idle")
                            for reg, value in VPH_24P.items():
                                q.writel(VPH + reg, value)
                        # qtest keeps its own virtual time across loadvm. Match the
                        # save instant so the restored timer has one tick left.
                        for _ in range(37):
                            q.cmd(f"clock_step {VPH_TICK_NS}")
                        if first:
                            self.assertEqual(q.readl(VPH + 0x11C), 0x705)
                            hmp("savevm active")
                            q.writel(VPH + 0x100, 0)
                        hmp("loadvm active")
                        self.assertEqual(q.readl(VPH + 0x11C), 0x705)
                        for expected in (0x806, 0x907, 0, 0x101):
                            q.cmd(f"clock_step {VPH_TICK_NS}")
                            self.assertEqual(q.readl(VPH + 0x11C), expected)
                        hmp("loadvm idle")
                        for reg, value in VPH_24P.items():
                            q.writel(VPH + reg, value)
                        self.assertEqual(q.readl(VPH + 0x11C), 0)
                    finally:
                        client.close()
                finally:
                    q.close()

    def test_24p_display_cadence_refuses_other_board_clocks(self):
        for machine in ("sony-a6400", "sony-a7c"):
            with self.subTest(machine=machine):
                result = subprocess.run(
                    [str(QEMU), "-M", machine, "-global", "cxd90014-vph.movie-24p-cadence=on",
                     "-accel", "qtest", "-display", "none", "-serial", "none", "-net", "none",
                     "-monitor", "none", "-qtest", "stdio"],
                    input=b"", capture_output=True, timeout=10)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(b"movie-24p-cadence needs", result.stderr)

    def test_4k30_clock_refuses_missing_board_or_codec_policy(self):
        for machine, limits in (("sony-a6400", True), ("sony-a7c", True),
                                ("sony-a6400,movie-60p-clock=on", False)):
            with self.subTest(machine=machine, codec_limits=limits):
                result = subprocess.run(
                    [str(QEMU), "-M", machine + ",movie-codec-hle=on,audio-io=on",
                     "-global", "cxd90045-imola.movie-4k30-clock=on",
                     "-global", f"cxd90045-imola.codec-limits={'on' if limits else 'off'}",
                     "-accel", "qtest", "-display", "none", "-serial", "none", "-net", "none",
                     "-monitor", "none", "-qtest", "stdio"],
                    input=b"", capture_output=True, timeout=10)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(b"movie-4k30-clock needs", result.stderr)

    def test_movie_restart_needs_a_drained_final_picture_and_both_close_commands(self):
        def experiment(case):
            extra = ["-global", "cxd90045-imola.codec-limits=on"]
            if case != "default":
                extra += ["-global", "cxd90045-imola.movie-restart=on"]
            q = Qtest(extra, "sony-a6400,movie-codec-hle=on,audio-io=on,movie-60p-clock=on")
            try:
                vcd = Vcd(q)
                self.assertEqual(q.readl(IMOLA + 0x80), 0)
                self.assertEqual(vcd.create() & 0xFFFF, 0)
                self.assertEqual(vcd.start(STOCK_W1, STOCK_W2) & 0xFFFF, 0)
                drain = case not in ("queued", "interrupt pending", "unacknowledged")
                vcd.send(1, 0x1F, b4=1, drain=drain,
                         words={0: int(case != "ordinary"), 1: BLK1, 7: AUG_NONVCL, 8: AUG_VCL})
                vcd.send(1, 0x23, b4=1, drain=drain)
                if case != "missing channel close":
                    vcd.send(1, 0x10, b4=2 if case == "wrong channel" else 1, drain=drain)
                if case != "missing END":
                    vcd.send(0, 0x11, drain=drain)
                if case == "new command":
                    vcd.create()
                if case in ("interrupt pending", "unacknowledged"):
                    q.cmd("clock_step 1000000")
                    self.assertEqual(q.readl(IMOLA + 0x4208), 0x20)
                    if case == "unacknowledged":
                        q.readl(IMOLA + 0x4034)
                        self.assertEqual(q.readl(IMOLA + 0x4208), 0)
                if case == "power up":
                    q.writel(IMOLA + 0x1004, 5)
                q.writel(IMOLA + 0x1004, 0)
                q.cmd("clock_step 1000000")
                self.assertEqual(q.readl(IMOLA + 0x80), int(case == "complete"))
                if case == "complete":
                    # The shutdown must not supply BOOTED or run the next open.
                    self.assertEqual(q.readl(IMOLA + 0x4208), 0)
                    q.writel(IMOLA + 0x80, 0)
                    q.cmd("clock_step 499999")
                    self.assertEqual(q.readl(IMOLA + 0x4208), 0)
                    q.cmd("clock_step 1")
                    self.assertEqual(q.readl(IMOLA + 0x4208), 0x10)
                    self.assertEqual(q.readl(IMOLA + 0x4030), 0x80000000)
                    self.assertEqual(q.readl(IMOLA + 0x4208), 0)
                    q.writel(IMOLA + 0x1004, 0)
                    self.assertEqual(q.readl(IMOLA + 0x80), 0)
                    self.assertEqual(vcd.create() >> 16, 2)
            finally:
                q.close()

        for case in ("complete", "default", "ordinary", "missing channel close",
                     "missing END", "wrong channel", "new command",
                     "queued", "interrupt pending", "unacknowledged", "power up"):
            with self.subTest(case=case):
                experiment(case)

    def test_repeated_shutdown_does_not_allocate_a_fifth_mailbox(self):
        q = Qtest(["-global", "cxd90045-imola.codec-limits=on",
                   "-global", "cxd90045-imola.movie-restart=on"],
                  "sony-a6400,movie-codec-hle=on,audio-io=on,movie-60p-clock=on")
        try:
            vcd = Vcd(q)
            for expected in (1, 2, 3, 1, 2, 3, 1):
                ch = vcd.create() >> 16
                self.assertEqual(ch, expected)
                q.write(BLK1, STOCK_W1)
                q.write(BLK2, STOCK_W2)
                vcd.send(ch, 0x1E, b4=ch, words={0: 0x200, 1: BLK1, 2: BLK2})
                vcd.send(ch, 0x1F, b4=ch, words={0: 1, 1: BLK1, 7: AUG_NONVCL, 8: AUG_VCL})
                vcd.send(ch, 0x23, b4=ch)
                vcd.send(ch, 0x10, b4=ch)
                vcd.send(0, 0x11)
                q.writel(IMOLA + 0x1004, 0)
                self.assertEqual(q.readl(IMOLA + 0x80), 1)
                q.writel(IMOLA + 0x1004, 5)
                q.writel(IMOLA + 0x80, 0)
                q.cmd("clock_step 1000000")
                self.assertEqual(q.readl(IMOLA + 0x4030), 0x80000000)
        finally:
            q.close()

    def check_movie_clock(self, machine, limits=True):
        extra = ["-global", "cxd90045-imola.codec-limits=on"] if limits else []
        q = Qtest(extra, machine + ",movie-codec-hle=on,audio-io=on")
        dma = 0xF3421000
        try:
            vcd = Vcd(q)
            vcd.create(es_size=1 << 20, es_base=0x88000000)
            q.writel(dma, 0x1D008000)
            q.writel(dma + 4, 0x10000)
            q.writel(dma + 0x38, 1)

            def bytes_in_20ms():
                q.cmd("clock_step 1000000")
                start = q.readl(dma + 0x14)
                q.cmd("clock_step 20000000")
                return q.readl(dma + 0x14) - start

            self.assertEqual(bytes_in_20ms(), 480 * 4)  # stock HD 60p pre-roll
            vcd.start(STOCK_W1, STOCK_W2)
            self.assertEqual(bytes_in_20ms(), 480 * 4)
            vcd.stop()
            self.assertEqual(bytes_in_20ms(), 480 * 4)  # muxer still draining
            vcd.start(STOCK_W1, w2_block(3, 30, 60, 42, 50000000,
                                         60000000, 64000000, ts=120000))
            self.assertEqual(bytes_in_20ms(), 960 * 4)  # HD 30p
        finally:
            q.close()

    @unittest.skipUnless(shutil.which("ffmpeg"), "FFmpeg is needed to decode the IDR")
    def test_a7c_movie_encodes_sensor_bars(self):
        q = Qtest(["-global", "cxd90045-imola.codec-limits=on"],
                  "sony-a7c,movie-codec-hle=on,liveview-source=bars")
        es_base = 0x88000000
        try:
            vcd = Vcd(q)
            vcd.create(es_size=1 << 20, es_base=es_base)
            vcd.start(w1_block(1920, 1080), w2_block(3, 30, 60, 42, 50000000,
                                                      60000000, 64000000))
            _, nv, nv_size, vcl, vcl_size = vcd.picture(0)
            data = q.read(es_base + nv, nv_size) + q.read(es_base + vcl, vcl_size)
        finally:
            q.close()

        stream = bytearray()
        while data:
            size = int.from_bytes(data[:4], "big")
            self.assertGreater(size, 0)
            self.assertLessEqual(size, len(data) - 4)
            stream.extend(b"\x00\x00\x00\x01" + data[4:4 + size])
            data = data[4 + size:]
        result = subprocess.run(
            ["ffmpeg", "-v", "error", "-xerror", "-threads", "1", "-f", "h264",
             "-i", "pipe:0", "-frames:v", "1", "-pix_fmt", "rgb24", "-f", "rawvideo", "-"],
            input=stream, capture_output=True, check=True, timeout=15)
        self.assertFalse(result.stderr)
        expected = [(1, 1, 1), (1, 1, 0), (0, 1, 1), (0, 1, 0),
                    (1, 0, 1), (1, 0, 0), (0, 0, 1), (0, 0, 0)]
        for y in (8, 24, 540, 1079):
            for column, rgb in enumerate(expected):
                offset = (y * 1920 + column * 240 + 120) * 3
                pixel = result.stdout[offset:offset + 3]
                self.assertEqual(tuple(value > 128 for value in pixel), rgb)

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


@unittest.skipUnless(QEMU.exists(), f"missing {QEMU}")
class ImolaCodecLimitsReviewFixes(unittest.TestCase):
    """Regression tests for the #860 review findings."""

    def session(self, es_size=ES_SIZE, extra=()):
        self.rep = Path(tempfile.mkdtemp(prefix="imola-cl-")) / "report.jsonl"
        q = Qtest(["-global", "cxd90045-imola.codec-limits=on",
                   "-global", f"cxd90045-imola.codec-report={self.rep}", *extra])
        self.addCleanup(q.close)
        vcd = Vcd(q)
        self.assertEqual(vcd.create(es_size) & 0xFFFF, 0)
        return q, vcd

    def events(self):
        return [json.loads(x) for x in self.rep.read_text().splitlines()]

    def ring_run(self, es_size, w2=STOCK_W2, pictures=3):
        q, vcd = self.session(es_size)
        q.cmd(f"memset {ES_BASE:#x} {es_size} 0xee")
        self.assertEqual(vcd.start(STOCK_W1, w2) & 0xFFFF, 0)
        pics = [vcd.picture(i) for i in range(pictures)]
        heads = []
        for _, nv_off, nv_len, v_off, v_len in pics:
            for off, n in ((nv_off, nv_len), (v_off, v_len)):
                if n:
                    self.assertLessEqual(off + n, es_size, "published past the ring")
                    head = q.read(ES_BASE + off, 5)
                    heads.append(head)
                    self.assertLessEqual(struct.unpack(">I", head[:4])[0], n,
                                         "published bytes are not an AU written by the model")
        vcd.stop()
        stop = next(e for e in self.events() if e["ev"] == "enc_stop")
        return pics, stop

    def test_short_ring_publishes_only_written_bytes(self):
        pics, stop = self.ring_run(1024)
        self.assertEqual(pics[0][2::2], (0, 0), "IDR that did not fit published as written")
        for _, _, nv_len, _, v_len in pics[1:]:
            self.assertGreater(nv_len + v_len, 0)
        self.assertEqual(stop["au_dropped"], 1)
        self.assertEqual(stop["es_bytes"], sum(nv + v for _, _, nv, _, v in pics))

    def test_exact_fit_and_one_byte_short(self):
        low = w2_block(3, 30, 60, 42, 512_000, 512_000, 512_000)
        pics, stop = self.ring_run(ES_SIZE, low)
        sizes = [nv + v for _, _, nv, _, v in pics]
        fits = [a64(nv) + v for _, _, nv, _, v in pics]
        self.assertEqual(max(fits), fits[0], "IDR is not the largest AU")
        self.assertEqual(sizes[1:], [au_bytes(512_000)] * 2)
        pics, stop = self.ring_run(fits[0], low)
        self.assertEqual(stop["au_dropped"], 0)
        self.assertEqual([nv + v for _, _, nv, _, v in pics], sizes)
        self.assertEqual(stop["es_bytes"], sum(sizes))
        pics, stop = self.ring_run(fits[0] - 1, low)
        self.assertEqual(stop["au_dropped"], 1)
        self.assertEqual(pics[0][2::2], (0, 0))
        self.assertEqual([nv + v for _, _, nv, _, v in pics[1:]], sizes[1:])
        self.assertEqual(stop["es_bytes"], sum(sizes[1:]))

    def test_rate_word_vectors_match_python(self):
        q, vcd = self.session()
        for word, base, _ in RATE_BOUNDARY_VECTORS:
            b = bytearray(STOCK_W2)
            struct.pack_into("<I", b, 0x24 if base == 6 else 0x2C, word)
            vcd.start(STOCK_W1, bytes(b))
        starts = [e for e in self.events() if e["ev"] == "enc_start"]
        self.assertEqual(len(starts), len(RATE_BOUNDARY_VECTORS))
        for (word, base, want), e in zip(RATE_BOUNDARY_VECTORS, starts):
            got = e["target_bps"] if base == 6 else e["cpb_bits"]
            self.assertEqual(got, want, f"C decode, word {word:#x} base {base}")
            self.assertEqual(decode_rate(word, base), want, f"Python decode, word {word:#x}")

    def test_uncached_alias_parameter_blocks(self):
        q, vcd = self.session()
        vcd.start(STOCK_W1, STOCK_W2, alias=0x20000000)
        start = next(e for e in self.events() if e["ev"] == "enc_start")
        self.assertTrue(start["valid"])
        self.assertEqual((start["width"], start["height"], start["target_bps"]),
                         (1920, 1080, 50_000_000))

    def test_odd_size_is_not_valid(self):
        q, vcd = self.session()
        vcd.start(w1_block(1921, 1080), STOCK_W2)
        vcd.start(w1_block(1920, 1081), STOCK_W2)
        starts = [e for e in self.events() if e["ev"] == "enc_start"]
        self.assertEqual([e["valid"] for e in starts], [False, False])

    def test_operator_override_is_labelled(self):
        q, vcd = self.session(extra=("-global", "cxd90045-imola.ref-card-write-bps=10000000",
                                     "-global", "cxd90045-imola.ref-encoder-mbps=500000"))
        vcd.start(STOCK_W1, STOCK_W2)
        start = next(e for e in self.events() if e["ev"] == "enc_start")
        refs = {r["name"]: r for r in start["refs"]}
        for name in ("card_write_peak", "card_write_target", "encoder_reference_mbps"):
            self.assertEqual(refs[name]["class"], "operator", name)
            self.assertIn("operator-set", refs[name]["source"])
        self.assertEqual(refs["declared_level_max_mbps"]["class"], "B")
        self.assertEqual(refs["stock_max_row_mbps"]["class"], "C")

    def test_sps_carries_size_and_timing(self):
        q, vcd = self.session()
        w2 = w2_block(3, 25, 50, 40, 25_000_000, 25_000_000, 25_000_000, nuit=1000, ts=50000)
        vcd.start(w1_block(1440, 1080), w2)
        _, nv_off, nv_len, _, _ = vcd.picture(0)
        es = q.read(ES_BASE + nv_off, nv_len)
        n = struct.unpack(">I", es[:4])[0]
        self.assertEqual(es[4], 0x67)
        self.assertEqual(parse_sps(es[4:4 + n]), (1440, 1080, 1000, 50000))


class RunShPlumbing(unittest.TestCase):
    def test_run_sh_options(self):
        text = RUN_SH.read_text()
        self.assertIn('if [ "${CODEC_LIMITS:-0}" = 1 ]; then', text)
        self.assertIn("SA+=(-global cxd90045-imola.codec-limits=on)", text)
        self.assertIn('SA+=(-global "cxd90045-imola.codec-report=$CODEC_REPORT")', text)
        self.assertRegex(text, re.compile(r'CODEC_LIMITS=1 needs MOVIE_CODEC_HLE=1'))

    def test_movie_clock_requires_explicit_opt_in(self):
        text = RUN_SH.read_text()
        self.assertIn('if [ "${MOVIE_60P_CLOCK:-0}" = 1 ] || [ "${MOVIE_4K30_CLOCK:-0}" = 1 ]; then\n'
                      '    MACHINE="$MACHINE,movie-60p-clock=on"\nfi', text)
        self.assertEqual(text.count("movie-60p-clock=on"), 1)
        self.assertIn('MOVIE_4K30_CLOCK=1 needs CODEC_LIMITS=1', text)
        self.assertEqual(text.count("cxd90045-imola.movie-4k30-clock=on"), 1)


if __name__ == "__main__":
    unittest.main()

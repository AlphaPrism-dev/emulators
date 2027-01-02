"""Static ILCE-6400 luma from the picture command. Only disposable virtual RAM is used."""

import base64
import hashlib
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from rear_panel import Qmp, hmp_cmd
from test_qemu_imola_codec_limits import (
    AUG_NONVCL,
    AUG_VCL,
    BLK1,
    BLK2,
    ES_BASE,
    IMOLA,
    QEMU,
    STOCK_W1,
    STOCK_W2,
    Vcd,
    w1_block,
)
from test_qemu_imola_gop_fidelity import w2_full
from test_qemu_opengate_camcore_imola import Qtest

OPA = 0x81F0FA00
PLANE = 0x27000000


def load(q, base, data):
    for pos in range(0, len(data), 32768):
        q.write(base + pos, data[pos:pos + 32768])


def read(q, base, size):
    parts = []
    for pos in range(0, size, 65536):
        n = min(size - pos, 65536)
        part = base64.b64decode(q.cmd(f"b64read {base+pos:#x} {n}").split()[1], validate=True)
        if len(part) != n:
            raise ValueError("Incomplete qtest read")
        parts.append(part)
    return b"".join(parts)


def bars(width, height):
    upper = bytes((235, 210, 170, 145, 106, 81, 41, 16)[8*x//width] for x in range(width))
    ramp = bytes(255*x//(width-1) for x in range(width))
    grid = bytes(16 if (16*x//width) & 1 else 235 for x in range(width))
    return upper*(3*height//4) + ramp*(7*height//8-3*height//4) + grid*(height-7*height//8)


def descriptor(q, plane=PLANE, base=OPA, field=1):
    q.write(base, struct.pack("<16I", plane, 0, 0, 0, field, 1, *([0]*10)))


def picture(vcd, ordinal, opa=OPA, stale=0x81F0EA00):
    # Offset 12 is not the descriptor. Keep the two words independent.
    vcd.q.writel(IMOLA+0x4024, 0)
    return vcd.send(1, 0x1F, b4=1, pic=ordinal,
                    words={1: stale, 2: opa, 7: AUG_NONVCL, 8: AUG_VCL})


def access_unit(q):
    result = bytearray()
    total = 0
    for table in (AUG_NONVCL, AUG_VCL):
        offset, size = struct.unpack("<II", q.read(table, 8))
        if not (0 < size < 1 << 20 and offset+size <= 0x6400000):
            raise ValueError("Invalid ES span")
        raw = read(q, ES_BASE+offset, size)
        pos = 0
        while pos < size:
            length, = struct.unpack_from(">I", raw, pos)
            pos += 4
            if not (length and pos+length <= size):
                raise ValueError("Incomplete NAL")
            if raw[pos] & 31 != 12:
                result.extend(b"\0\0\0\1")
                result.extend(raw[pos:pos+length])
            pos += length
        total += size
    return bytes(result), total


@unittest.skipUnless(QEMU.is_file(), f"missing {QEMU}")
class StaticLuma(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.directory = Path(temp.name)

    def start(self, name="main", *, uhd=False, mode="on", extra=()):
        args = ["-smp", "1", "-qtest-log", os.devnull, "-global", "cxd90045-imola.codec-limits=on",
                "-global", "cxd90045-imola.gop-fidelity=on", "-global",
                f"cxd90045-imola.codec-report={self.directory / (name+'.jsonl')}", *extra]
        if mode is not None:
            args.extend(["-M", f"imola-static-luma={mode}"])
        q = Qtest(args, self.directory / (name+".log"))
        self.addCleanup(q.close)
        vcd = Vcd(q)
        self.assertEqual(vcd.create() >> 16, 1)
        if uhd:
            args = (w1_block(3840, 2160),
                    w2_full(3, 12, 24, 8, 51, 57000000, 99999744, 104000000, nuit=5005))
        else:
            args = (STOCK_W1, STOCK_W2)
        self.assertEqual(vcd.start(*args) & 0xFFFF, 0)
        return vcd

    def test_explicit_off_and_default_keep_original_units(self):
        streams = []
        for mode in ("off", None):
            vcd = self.start(str(mode), mode=mode)
            self.assertEqual(picture(vcd, 0, opa=0), 0x10000)
            streams.append(access_unit(vcd.q))
        self.assertEqual(streams[0], streams[1])
        self.assertEqual(streams[0][1], 104271)

    def test_stale_slot_bytes_and_descriptor_are_distinct(self):
        vcd = self.start()
        descriptor(vcd.q)
        self.assertEqual(picture(vcd, 0, stale=0xDEADBE00), 0x10000)
        self.assertEqual(access_unit(vcd.q)[1], 104271)
        descriptor(vcd.q, base=OPA+1024)
        self.assertEqual(picture(vcd, 1, opa=OPA+1024), 0x10000)

    def test_group_zero_requires_a_matching_allocator(self):
        vcd = self.start()
        q = vcd.q
        # A misrouted START alone cannot select the separate cold policy.
        self.assertEqual(vcd.send(0, 0x1E, words={0: 0x200, 1: BLK1, 2: BLK2}), 0x10000)
        first = OPA - 0x80000
        descriptor(q, base=first)
        q.write(ES_BASE, b"preserve")
        q.writel(IMOLA+0x4020, 0)
        self.assertEqual(vcd.send(0, 0x1F, words={2: first, 7: AUG_NONVCL, 8: AUG_VCL}), 0)
        self.assertEqual(q.read(ES_BASE, 8), b"preserve")
        self.assertEqual(q.readl(IMOLA+0x4208), 0)

    def test_unmatched_inputs_do_not_publish_any_result(self):
        vcd = self.start()
        q = vcd.q
        marker = bytes(range(64))
        q.write(AUG_NONVCL, marker)
        q.write(AUG_VCL, marker)
        q.write(ES_BASE, marker)
        for opa, base, field in ((0, PLANE, 1), (OPA+1, PLANE, 1), (OPA+0x80000, PLANE, 1),
                                 (OPA, PLANE+4, 1), (OPA, PLANE+1920*1080*10, 1),
                                 (OPA, PLANE, 0), (OPA, 0xFFFFFFFF, 1)):
            with self.subTest(opa=opa, base=base, field=field):
                descriptor(q, base, field=field)
                self.assertEqual(picture(vcd, 0, opa=opa), 0)
                for address in AUG_NONVCL, AUG_VCL, ES_BASE:
                    self.assertEqual(q.read(address, 64), marker)
        descriptor(q)
        self.assertEqual(picture(vcd, 1), 0)
        self.assertEqual(picture(vcd, 0), 0x10000)

    def test_change_at_last_pixel_and_new_start(self):
        vcd = self.start()
        q = vcd.q
        descriptor(q)
        self.assertEqual(picture(vcd, 0), 0x10000)
        prior = q.read(AUG_VCL, 64)
        q.write(PLANE+1920*1080-1, b"\x7f")
        self.assertEqual(picture(vcd, 1), 0)
        self.assertEqual(q.read(AUG_VCL, 64), prior)
        descriptor(q, PLANE+1920*1080)
        self.assertEqual(picture(vcd, 1), 0x10000)
        vcd.stop()
        vcd.start(STOCK_W1, STOCK_W2)
        descriptor(q)
        self.assertEqual(picture(vcd, 0), 0x10000)

    def test_padded_pitch_and_unknown_timing_are_refused(self):
        vcd = self.start()
        q = vcd.q
        vcd.stop()
        pitch = bytearray(STOCK_W1)
        struct.pack_into("<I", pitch, 0x14, 1984)
        timing = bytearray(STOCK_W2)
        struct.pack_into("<H", timing, 0x36, 2003)
        for w1, w2 in ((bytes(pitch), STOCK_W2), (STOCK_W1, bytes(timing))):
            q.writel(IMOLA+0x4024, 0)
            self.assertEqual(vcd.start(w1, w2), 0)
            descriptor(q)
            self.assertEqual(picture(vcd, 0), 0)
        self.assertEqual(vcd.start(STOCK_W1, STOCK_W2), 0x10000)
        self.assertEqual(picture(vcd, 0), 0x10000)

    def test_too_many_literal_blocks_fail_before_publication(self):
        vcd = self.start()
        q = vcd.q
        descriptor(q)
        a = b"\x10\xeb"*960
        load(q, PLANE, (a + a[::-1])*540)
        q.write(AUG_VCL, bytes(range(64)))
        self.assertEqual(picture(vcd, 0), 0)
        self.assertEqual(q.read(AUG_VCL, 64), bytes(range(64)))
        q.cmd(f"memset {PLANE:#x} {1920*1080} 126")
        self.assertEqual(picture(vcd, 0), 0x10000)
        reports = [json.loads(row) for row in (self.directory/"main.jsonl").read_text().splitlines()]
        self.assertEqual(reports[-1], {"ev": "luma_rejected", "reason": "intra coding budget"})

    @unittest.skipUnless(shutil.which("ffmpeg"), "requires FFmpeg to decode H.264")
    def test_exact_luma_including_reordered_inter_pictures(self):
        for width, height, target, count in ((1920, 1080, 104271, 67), (3840, 2160, 297172, 27)):
            with self.subTest(width=width):
                vcd = self.start(str(width), uhd=width==3840)
                q = vcd.q
                source = bars(width, height)
                load(q, PLANE, source)
                descriptor(q)
                units, sizes = [], []
                for i in range(count):
                    self.assertEqual(picture(vcd, i), 0x10000)
                    unit, size = access_unit(q)
                    units.append(unit)
                    sizes.append(size)
                self.assertEqual(sum(sizes), target*count)
                if width == 1920:
                    self.assertGreater(sizes[0], target)
                    self.assertEqual(sum(sizes[:2]), 2*target)
                data = subprocess.run(
                    ["ffmpeg", "-v", "error", "-xerror", "-err_detect", "explode", "-threads", "1",
                     "-f", "h264", "-i", "pipe:0", "-fps_mode", "passthrough", "-pix_fmt", "yuv420p",
                     "-hash", "sha256", "-f", "framehash", "-"],
                    input=b"".join(units), capture_output=True, check=True, timeout=60,
                )
                expected = hashlib.sha256(source + b"\x80"*(width*height//2)).hexdigest()
                rows = [s.rsplit(",", 1)[-1].strip() for s in data.stdout.decode().splitlines()
                        if s and not s.startswith("#")]
                self.assertEqual(rows, [expected]*count)

    @unittest.skipUnless(shutil.which("ffmpeg"), "requires FFmpeg to decode H.264")
    def test_shifted_descriptor_selects_a_non_bar_scene(self):
        vcd = self.start()
        q = vcd.q
        location = PLANE + 4*1920*1080
        source = bytearray(b"\x31" * (1920*1080))
        for i, (x, y) in enumerate(((0, 0), (15, 15), (16, 16), (497, 273), (1919, 1079))):
            source[y*1920 + x] = 192+i
        load(q, location, source)
        # Two complete descriptors point at different valid planes.
        descriptor(q)
        descriptor(q, location, OPA+1024)
        self.assertEqual(picture(vcd, 0, opa=OPA+1024, stale=OPA), 0x10000)
        au, _ = access_unit(q)
        decoded = subprocess.run(
            ["ffmpeg", "-v", "error", "-xerror", "-err_detect", "explode", "-threads", "1",
             "-f", "h264", "-i", "pipe:0", "-pix_fmt", "yuv420p", "-f", "rawvideo", "-"],
            input=au, capture_output=True, check=True, timeout=30,
        )
        self.assertFalse(decoded.stderr)
        self.assertTrue(decoded.stdout == source + b"\x80"*(len(source)//2))

    def test_reject_incompatible_machine_and_codec(self):
        for machine, options, expected in (
                ("sony-a6400", [], "requires ILCE-6400"),
                ("sony-a7c,movie-codec-hle=on", [], "requires ILCE-6400"),
                ("sony-a6400,movie-codec-hle=on", [], "needs codec-limits"),
                ("sony-a6400,movie-codec-hle=on", ["-global", "cxd90045-imola.codec-limits=on"],
                 "needs codec-limits")):
            with self.subTest(machine=machine, options=options):
                ret = subprocess.run([str(QEMU), "-M", machine+",imola-static-luma=on", *options,
                                      "-nodefaults", "-display", "none", "-accel", "qtest"],
                                     check=False, capture_output=True, timeout=10)
                self.assertNotEqual(ret.returncode, 0)
                self.assertIn(expected, ret.stderr.decode())

    def test_static_reference_survives_vmstate(self):
        qimg = QEMU.with_name("qemu-img")
        if not qimg.is_file():
            self.skipTest("build qemu-img for VMState tests")
        disk = self.directory/"test.qcow2"
        sock = self.directory/"qmp"
        subprocess.run([str(qimg), "create", "-q", "-f", "qcow2", str(disk), "1M"], check=True, timeout=15)
        vcd = self.start(extra=["-qmp", f"unix:{sock},server=on,wait=off",
                                "-drive", f"if=none,id=case,file={disk},format=qcow2"])
        q = vcd.q
        client = Qmp(sock, q.proc)
        self.addCleanup(client.close)
        descriptor(q)
        q.cmd(f"memset {PLANE:#x} {1920*1080} 42")
        self.assertEqual(picture(vcd, 0), 0x10000)
        self.assertEqual(hmp_cmd(client, "savevm active").strip(), "")
        vcd.stop()
        vcd.start(STOCK_W1, STOCK_W2)
        q.write(PLANE, b"\x00")
        self.assertEqual(picture(vcd, 0), 0x10000)
        self.assertEqual(hmp_cmd(client, "loadvm active").strip(), "")
        self.assertEqual(q.read(PLANE, 1), b"*")
        self.assertEqual(picture(vcd, 1), 0x10000)
        q.write(PLANE, b"\x7f")
        self.assertEqual(picture(vcd, 2), 0)


if __name__ == "__main__":
    unittest.main()

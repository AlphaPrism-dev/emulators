"""ILCE-6400 group-zero allocation using disposable QEMU RAM and the public qtest interface."""

import json
import os
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from rear_panel import Qmp, hmp_cmd
from test_qemu_imola_codec_limits import IMOLA, QEMU, STOCK_W1, STOCK_W2
from test_qemu_opengate_camcore_imola import Qtest

BASE = 0x81D80000
CMD = BASE + 0x100
RES = BASE + 0x140
OPA = 0x81E8EA00
ES = 0xB3800000
PLANE = 0x27000000
HD_BYTES = 1920 * 1080
MACHINE = "audio-io=on,movie-60p-clock=on"
INIT = {8: 0x03C00000, 12: 0x02F80000, 16: 0x00BB0000, 28: 0x10001}
CREATE = {8: 0x08700F00, 12: 0x03010100, 16: 0x01000705,
          24: 0xA7000000, 28: 0x06400000, 32: 0x82400000, 36: 0x600000,
          40: ES, 44: 0x06400000, 48: 0xA1D91800, 52: 0x3F480}


def words(*values):
    return struct.pack(f"<{len(values)}I", *values)


class Mailbox:
    def __init__(self, q):
        self.q = q
        q.write(BASE + 0xC0 + 0x18, words(CMD, RES))
        q.write(BASE + 0xC0 + 0x38, words(1))
        q.writel(IMOLA + 0x90, BASE)
        q.writel(IMOLA + 0x4204, 0x1F0)
        self.boot()

    def boot(self):
        q = self.q
        q.writel(IMOLA + 0x80, 0)
        q.cmd("clock_step 500000")
        if q.readl(IMOLA + 0x4030) != 0x80000000:
            raise ValueError("Missing BOOTED event")

    def send(self, op, fields=None, *, channel=0, group=0, consume=0, index=0, value=0x80000000):
        q = self.q
        cmd = bytearray(64)
        cmd[0], cmd[1], cmd[4] = group, op, channel
        struct.pack_into("<H", cmd, 6, index)
        for offset, word in (fields or {}).items():
            struct.pack_into("<I", cmd, offset, word)
        slot = CMD + 0x4040 * group
        if group:
            q.write(BASE + 0xC0 + 0x18 + 8 * group, words(slot, slot + 64))
        q.write(slot, cmd)
        q.writel(IMOLA + 0x4000 + 4 * group, value)
        ack = q.readl(IMOLA + 0x4020 + 4 * group)
        for _ in range(consume):
            q.cmd("clock_step 250000")
            if q.readl(IMOLA + 0x4208) != 0x10 or q.readl(IMOLA + 0x4030) >> 28 != 2:
                raise ValueError("Missing result interrupt")
            q.writel(IMOLA + 0x4010, 1)
        return ack

    def start(self):
        self.q.write(OPA, STOCK_W1)
        self.q.write(OPA + 1024, STOCK_W2)
        return self.send(0x1E, {8: 0x08000200, 12: OPA, 16: OPA + 1024}, consume=1)

    def picture(self, index, *, final=False, changes=None, consume=0):
        pointer = OPA + (4 + 11 * index) * 1024
        self.q.write(pointer, words(PLANE, 0, 0, 0, 1, 1) + bytes(40))
        args = {8: int(final), 12: OPA, 16: pointer}
        args.update({36 + 4 * i: pointer + (7 + i) * 1024 for i in range(4)})
        args.update(changes or {})
        return self.send(0x1F, args, index=index, consume=consume)


@unittest.skipUnless(QEMU.is_file(), f"missing {QEMU}")
class ColdChannel(unittest.TestCase):
    def setUp(self):
        self.directory = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.sequence = 0

    def open(self, mode="on", *, extra=()):
        self.sequence += 1
        stem = self.directory / f"case-{self.sequence}"
        opts = ["-M", MACHINE, "-smp", "1", "-qtest-log", os.devnull]
        for prop in ("codec-limits=on", "gop-fidelity=on", "movie-restart=on",
                     f"codec-report={stem}.jsonl"):
            opts.extend(["-global", f"cxd90045-imola.{prop}"])
        if mode:
            opts.extend(["-global", f"cxd90045-imola.cold-channel={mode}"])
        q = Qtest([*opts, *extra], stem.with_suffix(".log"))
        self.addCleanup(q.close)
        return Mailbox(q), stem.with_suffix(".jsonl")

    def prepare(self, bus):
        self.assertEqual(bus.send(0x0D, INIT, consume=1), 0x10000)
        self.assertEqual(bus.send(0x0F, CREATE), 0x80000000)
        self.assertEqual(bus.start(), 0x10000)

    def test_create_frame_only_changes_with_explicit_policy(self):
        for mode, expected in ((None, 0x10000), ("off", 0x10000), ("on", 0x80000000)):
            with self.subTest(mode=mode):
                bus, report = self.open(mode)
                self.assertEqual(bus.send(0x0D, INIT, consume=1), 0x10000)
                self.assertEqual(bus.send(0x0F, CREATE, index=0x9600), expected)
                self.assertEqual(bus.q.readl(IMOLA + 0x4020), expected)
                self.assertEqual(json.loads(report.read_bytes())["ch"], (expected >> 16) & 255)
                self.assertEqual(bus.q.readl(IMOLA + 0x4208), 0)

    def test_each_create_input_is_checked_before_publication(self):
        bus, report = self.open()
        for offset in range(4, 56, 4):
            with self.subTest(offset=offset):
                bus.q.writel(IMOLA + 0x80, 1)
                bus.boot()
                self.assertEqual(bus.send(0x0D, INIT, consume=1), 0x10000)
                bad = CREATE | {offset: CREATE.get(offset, 0) ^ 1}
                self.assertEqual(bus.send(0x0F, bad), 0)
                self.assertEqual(bus.send(0x0F, CREATE), 0)
                self.assertEqual(bus.q.readl(IMOLA + 0x4208), 0)
        self.assertNotIn('"create_ch"', report.read_text())

    def test_create_needs_completed_init_and_group_zero(self):
        for case in ("absent", "pending", "wrong area", "wrong group", "duplicate", "stale"):
            with self.subTest(case=case):
                bus, _ = self.open()
                if case != "absent":
                    bus.send(0x0D, INIT, consume=int(case != "pending"))
                if case == "duplicate":
                    self.assertEqual(bus.send(0x0F, CREATE), 0x80000000)
                if case == "wrong area":
                    bus.q.write(BASE + 0xDC, words(RES + 64))
                ack = bus.send(0x0F, CREATE, group=int(case == "wrong group"),
                               value=0x80000001 if case == "stale" else 0x80000000)
                self.assertEqual(ack, 0)
                bus.q.cmd("clock_step 250000")
                self.assertEqual(bus.q.readl(IMOLA + 0x4208), 0x10 if case == "pending" else 0)

    def test_reject_invalid_start_and_out_of_sequence_traffic(self):
        bus, _ = self.open()
        q = bus.q
        for case in ("missing boot", "wrong init", "missing create", "wrong channel",
                     "wrong parameter", "no parameters", "picture before start",
                     "end without close", "close without final", "unknown"):
            with self.subTest(case=case):
                q.writel(IMOLA + 0x80, 1)
                if case == "missing boot":
                    self.assertEqual(bus.send(0x0D, INIT), 0)
                    continue
                bus.boot()
                if case == "wrong init":
                    self.assertEqual(bus.send(0x0D, INIT | {28: 0}), 0)
                    continue
                self.assertEqual(bus.send(0x0D, INIT, consume=1), 0x10000)
                if case != "missing create":
                    self.assertEqual(bus.send(0x0F, CREATE), 0x80000000)
                if case in ("missing create", "wrong channel", "wrong parameter", "no parameters"):
                    cmd = {8: 0x08000200, 12: OPA + int(case == "wrong parameter"), 16: OPA + 1024}
                    q.write(OPA, bytes(2048))
                    self.assertEqual(bus.send(0x1E, cmd, channel=int(case == "wrong channel")), 0)
                elif case == "picture before start":
                    self.assertEqual(bus.picture(0), 0)
                else:
                    self.assertEqual(bus.start(), 0x10000)
                    op = {"end without close": 0x11, "close without final": 0x10, "unknown": 0x4B}
                    self.assertEqual(bus.send(op[case]), 0)
                q.cmd("clock_step 1000000")
                self.assertEqual(q.readl(IMOLA + 0x4208), 0)
                q.writel(IMOLA + 0x1004, 0)
                self.assertEqual(q.readl(IMOLA + 0x80), 0)

    def test_pointer_and_channel_guards_preserve_result_memory(self):
        qcase = ({16: OPA - 1024}, {16: OPA + 0x80000}, {16: OPA + 1},
                 {24: OPA + 4096}, {36: OPA + 4096}, {40: 0}, {44: 0}, {48: 0})
        bus, _ = self.open()
        q = bus.q
        for changes in qcase:
            with self.subTest(changes=changes):
                q.writel(IMOLA + 0x80, 1)
                bus.boot()
                self.prepare(bus)
                q.write(ES, b"preserve")
                self.assertEqual(bus.picture(0, changes=changes), 0)
                q.cmd("clock_step 1000000")
                self.assertEqual(q.read(ES, 8), b"preserve")
                self.assertEqual(q.readl(IMOLA + 0x4208), 0)
                self.assertEqual(bus.picture(0), 0)

    def test_cold_restart_reuses_zero_after_a_complete_drain(self):
        bus, report = self.open()
        q = bus.q
        for i in range(5):
            if i:
                bus.boot()
            self.prepare(bus)
            self.assertEqual(bus.picture(0, final=True, consume=3), 0x10000)
            self.assertEqual(bus.send(0x23), 0x10000)
            self.assertEqual(bus.send(0x10), 0x10000)
            self.assertEqual(bus.send(0x11), 0x10000)
            q.writel(IMOLA + 0x1004, 0)
            self.assertEqual(q.readl(IMOLA + 0x80), 1)
            self.assertEqual(q.readl(IMOLA + 0x4208), 0)
        rows = [json.loads(line) for line in report.read_text().splitlines()]
        self.assertEqual([o["ev"] for o in rows], ["create_ch", "enc_start", "enc_stop"] * 5)
        self.assertEqual([o["ch"] for o in rows[::3]], [0] * 5)
        self.assertEqual([o["frames"] for o in rows[2::3]], [1] * 5)

    def test_cold_policy_needs_clock_restart_and_gop(self):
        options = ["codec-limits", "gop-fidelity", "movie-restart"]
        for omit in ("gop-fidelity", "movie-restart"):
            args = ["-global", "cxd90045-imola.cold-channel=on"]
            for prop in options:
                if prop != omit:
                    args.extend(["-global", f"cxd90045-imola.{prop}=on"])
            res = subprocess.run([str(QEMU), "-M", "sony-a6400,movie-codec-hle=on," + MACHINE,
                                  *args, "-display", "none", "-accel", "qtest", "-nodefaults"],
                                 check=False, capture_output=True, timeout=10)
            self.assertNotEqual(res.returncode, 0)
            self.assertIn(b"cold-channel needs", res.stderr)

    def test_vmstate_retains_the_allocator_and_picture_number(self):
        qimg = QEMU.with_name("qemu-img")
        if not qimg.is_file():
            self.skipTest("build qemu-img for VMState tests")
        disk = self.directory / "test.qcow2"
        sock = self.directory / "qmp"
        subprocess.run([str(qimg), "create", "-q", "-f", "qcow2", str(disk), "1M"], check=True, timeout=15)
        bus, _ = self.open(extra=["-qmp", f"unix:{sock},server=on,wait=off",
                                  "-drive", f"if=none,id=case,file={disk},format=qcow2"])
        q = bus.q
        client = Qmp(sock, q.proc)
        self.addCleanup(client.close)
        self.assertEqual(bus.send(0x0D, INIT, consume=1), 0x10000)
        self.assertEqual(hmp_cmd(client, "savevm initialized").strip(), "")
        self.assertEqual(bus.send(0x0F, CREATE), 0x80000000)
        self.assertEqual(bus.start(), 0x10000)
        self.assertEqual(bus.picture(0, consume=2), 0x10000)
        self.assertEqual(hmp_cmd(client, "savevm active").strip(), "")
        self.assertEqual(bus.picture(0), 0)
        self.assertEqual(hmp_cmd(client, "loadvm active").strip(), "")
        self.assertEqual(bus.picture(1, consume=2), 0x10000)
        self.assertEqual(hmp_cmd(client, "loadvm initialized").strip(), "")
        self.assertEqual(bus.send(0x0F, CREATE), 0x80000000)
        self.assertEqual(bus.send(0x0F, CREATE), 0)


if __name__ == "__main__":
    unittest.main()

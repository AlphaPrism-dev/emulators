#!/usr/bin/env python3
"""A7R2 front-end regressions. No NAND, camera or proprietary image needed."""
import binascii
from hashlib import sha256
import os
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile
import time
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from prepare_a7r2 import ROOT, decode_frames

QEMU = Path(os.environ.get("A7R2_QEMU", ROOT / "qemu/build/qemu-system-arm")).resolve()
PIG = 0xf3120000
P2S = 0xfc088000
EOI = 0xfc01ff00


def crc(frame):
    return frame[:126] + binascii.crc_hqx(frame[:126], 0xffff).to_bytes(2, "little")


class Frames(unittest.TestCase):
    def test_pair(self):
        a = crc(bytes([0x20]) + bytes(125))
        b = crc(bytes([0x30, 0, 6, 0, 3, 2, 0, 0, 0x12, 0x45]) + bytes(116))
        out = decode_frames(a + b)
        self.assertEqual(out[:128], a)
        self.assertEqual(out[137], 5)
        self.assertEqual(decode_frames(out), out)
        for bad in (b"", a + a, a + b[:-1] + bytes([b[-1] ^ 1]),
                    a + crc(b[:2] + b"\xff" + b[3:]), a + crc(b[:4] + b"\x04" + b[5:])):
            with self.assertRaises(ValueError):
                decode_frames(bad)


class Board(unittest.TestCase):
    def test_hle_requires_opt_in(self):
        with tempfile.TemporaryDirectory() as tmp:
            vm = subprocess.run([QEMU, "-M", "sony-a7r2", "-accel", "qtest",
                                 "-display", "none", "-nodefaults"],
                                cwd=tmp, capture_output=True, text=True, timeout=10)
        self.assertNotEqual(vm.returncode, 0)
        self.assertIn("research-hle=on is required", vm.stderr)

    def run_bus(self, commands, submicro=False, still=False, source=None, audio=False,
                uhs=False, pcm=False, card=False, movie_luma=False, zoom_idle=False,
                live_grid=False, pcie=False, beaune=False, peer=None,
                syshs=False, subcount=False, irq_events=None):
        # qtest drives virtual time. No TCG CPUs are running to ack the VD gate.
        with tempfile.TemporaryDirectory() as tmp:
            kernel = Path(tmp) / "empty"
            kernel.write_bytes(bytes(4096))
            machine = "sony-a7r2,research-hle=on"
            if uhs:
                machine += ",sd-uhs-u3=on"
            if pcm:
                machine += ",audio-capture=on"
            if pcie:
                machine += ",pcie-linkup=on"
            if beaune:
                machine += ",beaune=on"
            if still:
                machine += ",still-capture=on"
            if source is not None:
                scene = Path(tmp) / "input.pnm"
                scene.write_bytes(source)
                machine += f",still-source=file:{scene}"
            if submicro:
                frames = Path(tmp) / "frames"
                frames.write_bytes(crc(b"\x20" + bytes(127)) + crc(b"\x30" + bytes(127)))
                machine += f",submicro=on,submicro-frames={frames}"
            args = [QEMU, "-accel", "qtest", "-qtest", "stdio", "-qtest-log", "none",
                    "-M", machine, "-m", "1024M", "-kernel", kernel, "-display", "none",
                    "-serial", "null", "-global", "cxd90014-vph.cpu-sync=off",
                    "-global", "cxd90014-aif.lv-source=bars"]
            if audio:
                args += ["-global", "cxd90014-sa.audio-boot=on"]
            if peer:
                args += ["-chardev", f"socket,id=beaune,path={peer}"]
            if movie_luma:
                args += ["-global", "cxd90014-ppu.movie-luma=on"]
            if zoom_idle:
                args += ["-global", "cxd90014-sa.zoom-idle=on"]
            if live_grid:
                args += ["-global", "cxd90014-opd.live-grid=on"]
            if syshs:
                args += ["-global", "cxd90014-vph.syshs-frame-pulse=on"]
            if subcount:
                args += ["-global", "cxd90014-vph.sysv-subcount=on"]
            if card:
                sd = Path(tmp) / "sd.img"
                with sd.open("wb") as f:
                    f.truncate(4 << 30)  # sparse SDHC, no firmware or partition
                args += ["-drive", f"if=sd,format=raw,file={sd}"]
            with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  text=True, cwd=tmp) as vm:
                try:
                    for cmd, expected in commands:
                        vm.stdin.write(cmd + "\n")
                        vm.stdin.flush()
                        result = vm.stdout.readline().strip()
                        while irq_events is not None and result.startswith("IRQ "):
                            _, edge, index = result.split()
                            irq_events.append((edge, int(index)))
                            result = vm.stdout.readline().strip()
                        self.assertTrue(result.startswith("OK"), (cmd.split()[:3], result))
                        if callable(expected):
                            expected(result.split()[1])
                        elif expected is not None:
                            self.assertEqual(int(result.split()[1], 0), expected, cmd)
                finally:
                    vm.terminate()
                    vm.wait(timeout=5)

    def test_movie_syshs(self):
        # IRQ outputs 0, 1, 2 and 3 are SYSV, two displays and SYSHS.
        for enabled in (False, True):
            events = []
            commands = [("irq_intercept_out /machine/peripheral/vph sysbus-irq", None)]
            for arm in (2, 1, 3, 0):
                commands.extend([write(0xf340204c, arm), ("clock_step 33367000", None)])
            commands.extend([("clock_step 200000", None), read(0xf3402098, 4)])
            self.run_bus(commands, syshs=enabled, irq_events=events)
            for index, count in ((0, 4), (3, 2 if enabled else 0)):
                self.assertEqual([edge for edge, line in events if line == index],
                                 ["raise", "lower"] * count)

    def test_movie_sysv_subcount(self):
        count = 0xf3402094
        self.run_bus([write(count, 42), ("clock_step 1000000", None), read(count, 42)])
        self.run_bus([
            read(count, 0), ("clock_step 1000000", None), read(count, 180),
            write(0xf340202c, 216000), ("clock_step 32367000", None),
            read(count, 0), read(count + 4, 1),
            ("clock_step 39999999", None), read(count, 7199),
            ("clock_step 1", None), read(count, 0), read(count + 4, 2),
        ], subcount=True)

    def test_movie_pcie_link(self):
        dbi = 0xf0100000
        ctrl = dbi + 0x1000
        # The board's fallback I/O region only echoes writes.
        self.run_bus([read(dbi, 0), write(ctrl, 0x80000001), read(ctrl, 0x80000001)])
        self.run_bus([
            read(dbi, 0x200010cf), read(dbi + 8, 0x06040000),
            read(ctrl, 0), write(ctrl, 0x40000000), read(ctrl, 0),
            write(ctrl, 0), write(ctrl, 0x80000000), read(ctrl, 0x80000000),
            ("writeb 0xf0101000 1", None), read(ctrl, 0xc0000001),
            ("readb 0xf0101003", 0xc0), ("readw 0xf0100082", 0x2011),
            ("writew 0xf0100080 0x103", None), read(dbi + 0x80, 0x20110103),
            write(ctrl, 0xc0000000), read(ctrl, 0x80000000),
            read(dbi + 0x80, 0x103), write(ctrl, 1), read(ctrl, 1),
        ], pcie=True)

    def test_movie_pcie_configuration(self):
        ctrl, bridge, cfg = 0xf0101000, 0x3f000000, 0x3c000000
        rc = 0xf0100000
        start = [
            write(rc + 0x38, 0xffffffff), read(rc + 0x38, 0),
            write(bridge, 0x40000000), read(bridge, 0x40000000),
            write(bridge + 0x200, 0x100), read(cfg, 0xffffffff),
            read(bridge + 0x800, 0x200), write(bridge + 0x800, 0x200),
            read(bridge + 0x800, 0), write(ctrl, 0x80000001),
            read(rc + 0x844, 0x40),
        ]
        self.run_bus(start + [read(cfg, 0xffffffff)], pcie=True)
        self.run_bus(start + [
            read(cfg, 0x9093104d), write(cfg, 0), read(cfg, 0x9093104d),
            write(bridge + 0x200, 0x101), read(cfg, 0xffffffff),
            write(bridge + 0x200, 0x100), write(bridge + 0x800, 0x200),
            write(cfg + 0x10, 0xffffffff), read(cfg + 0x10, 0xffff0004),
            write(cfg + 0x18, 0xffffffff), read(cfg + 0x18, 0xfff00004),
            write(cfg + 0x20, 0xffffffff), read(cfg + 0x20, 0xe0000004),
            write(cfg + 0x10, 0x60100000), write(cfg + 0x18, 0x60000000),
            write(cfg + 0x20, 0x40000000), write(cfg + 4, 6),
            write(0x60102000, 0x123), write(0x60000000, 0x456),
            write(0x5fc05fd0, 0x789), read(0x60102000, 0x123),
            read(0x60000000, 0x456), read(0x5fc05fd0, 0x789),
            write(0x407f0000, 0x11223344), write(0x407ffffc, 0xaabbccdd),
            read(0x407f0000, 0x11223344), read(0x407ffffc, 0xaabbccdd),
            write(cfg + 0x20, 0x60000000), read(0x607f0000, 0x11223344),
            read(0x607ffffc, 0xaabbccdd), read(0x7fc05fd0, 0x789),
            write(cfg + 0x20, 0x40000000),
            write(cfg + 0x10, 0x60200000), read(0x60202000, 0x123),
            write(ctrl, 0), read(cfg, 0xffffffff),
        ], pcie=True, beaune=True)

    def test_beaune_mailbox(self):
        self.check_beaune_mailbox(b"AVC1")

    def test_beaune_stream_dma(self):
        self.check_beaune_mailbox(b"AVC2PCM1")

    def check_beaune_mailbox(self, features):
        # Use blank RAM images. This exercises the transport without Sony files.
        cfg, bar = 0x3c000000, 0x60100000

        def wait(addr, value):
            stop = time.monotonic() + 3
            seen = []
            while not seen or seen[-1] != value:
                self.assertLess(time.monotonic(), stop, (hex(addr), seen[-1:]))
                yield f"readl {bar + addr:#x}", lambda x: seen.append(int(x, 0))
                if seen[-1] != value:
                    time.sleep(0.002)

        def sequence(server):
            with server.accept()[0] as conn, conn.makefile("rb") as stream:
                conn.settimeout(3)
                yield write(0xf0101000, 0x80000001)
                yield write(0x3f000200, 0x100)
                yield write(cfg + 0x10, bar)
                yield write(cfg + 0x20, 0x40000000)
                yield write(cfg + 4, 6)
                yield write(bar + 0x2000, 0)
                yield read(bar + 0x4000, 0)
                yield write(0x5fc05fd0, 0x94000000)
                yield write(bar + 0x2000, 0)
                request = stream.read(264)
                self.assertEqual(request[:4], b"BOOT")
                self.assertEqual(request[8:44], struct.pack("<I", 0x94000000) + bytes(32))
                self.assertEqual(request[44:76], sha256(bytes(18892)).digest())
                self.assertEqual(request[76:108], sha256(bytes(2953492)).digest())
                tag = request[4:8]
                result = struct.pack("<II", 0x02000000, 0x12345678) + bytes(56)
                conn.sendall(b"RSLT" + bytes(4) + result)
                conn.sendall(b"RSLT" + tag + bytes(64))
                conn.sendall(b"FREE" + tag + struct.pack("<I", 17) + bytes(60))
                welcome = (struct.pack("<II", 2, 1) + features).ljust(64, b"\0")
                conn.sendall(b"FREE" + tag + welcome)
                yield from wait(0x4000, 1)
                # The ARM firmware copies 512 bytes and reads back each word.
                for off in range(0, 512, 4):
                    yield write(0x407f0000 + off, off | 0xaa000000)
                    yield read(0x407f0000 + off, off | 0xaa000000)
                    if off % 128 == 124:
                        start = off - 124
                        payload = b"".join(struct.pack("<I", i | 0xaa000000)
                                           for i in range(start, start + 128, 4))
                        self.assertEqual(stream.read(264), b"PARM" + tag +
                                         struct.pack("<HH", start, 128) + payload + bytes(124))
                yield write(0x407f0200, 0x1234)
                yield read(bar + 0x4088, 0)
                yield write(bar + 0x5000, 0x02000000)
                yield write(bar + 0x4004, 1)
                self.assertEqual(stream.read(264), b"PARM" + tag +
                                 struct.pack("<HHI", 512, 4, 0x1234) + bytes(248))
                yield read(bar + 0x4000, 1)
                yield write(bar + 0x5004, 7)
                yield write(bar + 0x4004, 1)
                yield read(bar + 0x4000, 0)
                self.assertEqual(stream.read(264), b"SEND" + tag + result[:4] + bytes(252))
                second = b"SEND" + tag + result[:4] + struct.pack("<I", 7) + bytes(248)
                self.assertEqual(stream.read(264), second)
                conn.sendall(b"FREE" + tag + bytes(64))
                yield from wait(0x4000, 1)
                yield write(bar + 0x4004, 1)
                yield read(bar + 0x4000, 0)
                self.assertEqual(stream.read(264), second)
                conn.sendall(b"RSLT" + tag + result[:15])
                yield read(bar + 0x4088, 0)
                conn.sendall(result[15:])
                yield from wait(0x4088, 1)
                yield read(bar + 0x40b0, 4)
                yield read(bar + 0x40a4, 4)
                yield write(bar + 0x5204, 0)
                yield read(bar + 0x5204, 0x12345678)
                yield write(bar + 0x408c, 1)
                yield read(bar + 0x4088, 0)
                yield read(bar + 0x40b0, 0)
                self.assertEqual(stream.read(264), b"RACK" + tag + result[:4] + bytes(252))
                # Drain both commands and arm a single input sync. The
                # result following VREQ serves as an ordering barrier.
                conn.sendall((b"FREE" + tag + bytes(64)) * 2)
                conn.sendall(b"VREQ" + tag + bytes(64))
                conn.sendall(b"RSLT" + tag + result)
                yield from wait(0x4088, 1)
                yield write(bar + 0x408c, 1)
                self.assertEqual(stream.read(264)[:8], b"RACK" + tag)
                yield write(0xf340204c, 1)
                yield ("clock_step 33367000", None)
                self.assertEqual(stream.read(264), b"VSYN" + tag + bytes(256))
                yield ("clock_step 33367000", None)
                # Video DMA requires the matching ARM setup. A gap, a stale
                # epoch and a write outside the first picture must be ignored.
                def fragment(addr, length=4, epoch=tag):
                    return b"VDMA" + epoch + struct.pack("<II", addr, length) + b"\x7b" * 56

                video, info = 0x50E10000, 0x43EF96F0
                conn.sendall(fragment(video) + b"RSLT" + tag + result)
                yield from wait(0x4088, 1)
                yield read(0x90E10000, 0)
                yield write(bar + 0x408c, 1)
                self.assertEqual(stream.read(264)[:8], b"RACK" + tag)
                setup = (0x0A300000, 0, 0x10E10000, 32 << 20, 0x12E10000,
                         512 << 10, 0x3EF96F0, 512, 0x3EF56D0, 512)
                for i, word in enumerate(setup):
                    yield write(bar + 0x5000 + i * 4, word)
                yield write(bar + 0x4004, 1)
                self.assertEqual(stream.read(264)[8:48], struct.pack("<10I", *setup))
                conn.sendall(fragment(video + 4) + fragment(video, 57) + fragment(video, 4, bytes(4)))
                conn.sendall(fragment(info) + fragment(video) + fragment(info, 56) +
                             fragment(info + 56, 9) + fragment(info + 56, 8) + fragment(video + 4))
                conn.sendall(b"RSLT" + tag + result)
                yield from wait(0x4088, 1)
                yield read(0x90E10000, 0x7b7b7b7b)
                yield read(0x90E10004, 0)
                yield read(0x83EF96F0, 0x7b7b7b7b)
                yield read(0x83EF972C, 0x7b7b7b7b)
                yield read(0x83EF9730, 0)
                yield write(bar + 0x408c, 1)
                self.assertEqual(stream.read(264)[:8], b"RACK" + tag)
                if features == b"AVC2PCM1":
                    def commit(data_end, index_end):
                        ends = struct.pack("<II", data_end, index_end)
                        conn.sendall(b"VEND" + tag + ends + bytes(56))
                        self.assertEqual(stream.read(264), b"DACK" + tag + ends + bytes(248))

                    commit(video + 4, info + 64)
                    audio, ainfo = 0x52e10000, 0x43ef56d0
                    for i in range(2):
                        conn.sendall(fragment(ainfo, 32) + fragment(audio, 48) + fragment(ainfo, 32))
                        commit(audio + 48, ainfo + 32)
                        yield read(audio + 0x40000000 + 44, 0x7b7b7b7b)
                        yield read(ainfo + 0x40000000 + 28, 0x7b7b7b7b)
                        audio += 48
                        ainfo += 32
                    conn.sendall(fragment(video + 4) + fragment(info + 64, 32))
                    commit(video + 8, info + 96)
                    yield read(0x90e10004, 0x7b7b7b7b)
                    # A partial index must not be acknowledged. RACK is a barrier.
                    conn.sendall(fragment(audio) + fragment(ainfo, 28))
                    ends = struct.pack("<II", audio + 4, ainfo + 28)
                    conn.sendall(b"VEND" + tag + ends + bytes(56) + b"RSLT" + tag + result)
                    yield from wait(0x4088, 1)
                    yield write(bar + 0x408c, 1)
                    self.assertEqual(stream.read(264)[:8], b"RACK" + tag)
                yield write(cfg + 4, 0)
                yield write(cfg + 4, 6)
                yield read(bar + 0x5204, 0)
                # A fresh boot drops in-flight commands. A legacy peer
                # grants one slot using an all-zero FREE payload.
                yield write(bar + 0x2000, 0)
                boot = stream.read(264)
                self.assertEqual(boot[:4], b"BOOT")
                self.assertNotEqual(boot[4:8], tag)
                conn.sendall(b"FREE" + tag + struct.pack("<I", 2) + bytes(60))
                conn.sendall(b"FREE" + boot[4:8] + bytes(64))
                yield from wait(0x4000, 1)
                yield read(0x407f0000, 0)
                yield write(0x407f0000, 0x456)
                yield write(bar + 0x5000, 0x02000000)
                yield write(bar + 0x4004, 1)
                yield read(bar + 0x4000, 0)
                self.assertEqual(stream.read(264), b"SEND" + boot[4:8] + result[:4] + bytes(252))

        with tempfile.TemporaryDirectory() as tmp, socket.socket(socket.AF_UNIX) as server:
            peer = str(Path(tmp) / "peer")
            server.bind(peer)
            server.listen(1)
            server.settimeout(5)
            self.run_bus(sequence(server), pcie=True, beaune=True, peer=peer, syshs=True)

    def test_opd_live_grid(self):
        base = 0xf3030000
        desc, result = 0x9037e100, 0x9037e280
        columns = list(range(0, 45, 4))
        rows = [0, 3, 6, 9, 13, 17, 21, 24, 27, 30]

        def sequence(enabled):
            for offset in (0x108, 0x148, 0x308):
                yield write(base + offset, 0xff)
            yield write(base + 0x1098, desc & 0x3fffffff)
            yield write(base + 0x109c, result & 0x3fffffff)
            for i, edge in enumerate(columns + rows):
                yield f"writeb {desc + 0x10 + i:#x} {edge}", None
            yield write(result - 4, 0x11223344)
            yield write(result + 0xf48, 0xfaceaecb)
            yield write(base + 0xc, 2)
            yield write(base + 0x1098, 0)
            yield write(base + 0x109c, 0)
            yield step(999999)
            yield read(base + 0x104, 0)
            yield read(result + 0xf48, 0xfaceaecb)
            yield step(1)
            yield read(base + 0x104, 1)
            yield read(result - 4, 0x11223344)
            yield read(result + 0xf48, 0xface1000 if enabled else 0xfaceaecb)
            for y in range(9):
                for x in range(11):
                    p = result + (y * 11 + x) * 12
                    count = (rows[y + 1] - rows[y]) * 256 if enabled else 0
                    yield read(p, count)
                    yield read(p + 4, 19 * count)
                    yield read(p + 8, 19 * 853 if enabled else 0)

        for enabled in (False, True):
            self.run_bus(sequence(enabled), still=True, live_grid=enabled)

    def test_opd_live_grid_rejects_invalid_jobs(self):
        def sequence():
            for offset in (0x108, 0x148, 0x308):
                yield write(0xf3030000 + offset, 0xff)
            for i in range(22):
                yield f"writeb {0x90100010 + i:#x} {i}", None
            for reg, value in [(0xf3031084, 0x1100), (0xf3030208, 0xff),
                               (0xf3031098, 0), (0xf3031098, 0x3ffffff0),
                               (0xf303109c, 0x3ffff100), (0x90100024, 25)]:
                yield write(0xf3031084, 0)
                yield write(0xf3030208, 0)
                yield write(0xf3031098, 0x10100000)
                yield write(0xf303109c, 0x10200000)
                yield write(reg, value)
                yield write(0xf303000c, 2)
                yield step(1000000)
                yield read(0x90200000, 0)
                yield read(0x90200f48, 0)
                yield read(0xbffff100, 0)

        self.run_bus(sequence(), live_grid=True)

    @staticmethod
    def movie_job(side, base, overrides=None):
        unit = 0xf3850000 + side * 0x100000
        registers = {
            0x24: 1984, 0x28: 2160, 0x2c: 1984, 0x30: 540,
            0xa0: side, 0xf8: 1856 * side, 0x400: 0x64000000 + (side << 24),
            0x420: 0x34800000 + 1920 * side, 0x46c: 7680,
            0x4a4: base + 1920 * side, 0x4b0: 64 * (1 + side),
            0x1c00: 1, 0x1c04: 2 - side, 0x1c30: side,
        }
        registers.update(overrides or {})
        for offset, value in registers.items():
            yield write(unit + offset, value)
        yield write(unit + 0x500, 1)

    def test_movie_luma_halves(self):
        def sequence():
            for base, first in [(0x1b7c6000, 1), (0x1bfaf000, 0)]:
                start = 0x80000000 + base
                end = start + 3840 * 2160
                yield write(start - 4, 0x11223344)
                yield write(end, 0x55667788)
                for side in (first, 1 - first):
                    unit = 0xf3850000 + side * 0x100000
                    yield from self.movie_job(side, base)
                    # The destination belongs to this kick even when the
                    # guest prepares the next one before the timer fires.
                    yield write(unit + 0x4a4, 0)
                    yield step(999999)
                    yield read(unit + 0x610, 0)
                    yield read(start + 1920 * side, 0)
                    yield step(1)
                    yield read(unit + 0x610, 1)
                    yield write(unit + 0x610, 1)
                    if side == first:
                        yield read(start + 1920 * (1 - side), 0)
                        yield read(end - 3840 + 1920 * (1 - side), 0)
                for y in (0, 1, 1080, 2159):
                    for i, level in enumerate((191, 170, 134, 112, 79, 57, 22, 16)):
                        addr = start + 3840 * y + 480 * i
                        yield read(addr, level * 0x01010101)
                        yield read(addr + 476, level * 0x01010101)
                yield read(start - 4, 0x11223344)
                yield read(end, 0x55667788)
                yield write(end, 0)
        self.run_bus(sequence(), still=True, movie_luma=True)

    def test_movie_luma_disabled(self):
        for still, enable in [(True, False), (False, True)]:
            self.run_bus([*self.movie_job(0, 0x1b7c6000), step(1000000),
                          read(0x9b7c6000, 0),
                          read(0xb4800000, 0xbf80bf80 if still else 0)],
                         still=still, movie_luma=enable)

    def test_movie_luma_rejects_other_jobs(self):
        def sequence():
            for side in (0, 1):
                for bad in ({0x24: 1920}, {0x30: 648}, {0xa0: 1 - side},
                            {0x400: 0x62000000}, {0x46c: 3840}, {0xf8: 64},
                            {0x1c30: 1 - side}, {0x1c04: 0}, {0x4b0: 0},
                            {0x4a4: 0x60000000}, {0x4a4: 0x1b7c6004},
                            {0x4a4: 0x1b7c6000 + 1920 * (1 - side)}):
                    yield from self.movie_job(side, 0x1b7c6000, bad)
                    yield step(1000000)
                    for x in (0, 4, 1920):
                        yield read(0x9b7c6000 + x, 0)
        self.run_bus(sequence(), still=True, movie_luma=True)

    @staticmethod
    def zoom_start():
        sa = 0xf35c0000
        return [
            write(0x83e81d2c, 0x40500200), write(0x83e81d30, 0x40399700),
            write(sa, 1), write(sa + 8, 0x80000000), write(sa + 0x30, 0x105e8200),
            write(sa + 0x110, 0x83e81a00), write(sa + 0x150, 0x03e81d00),
            write(sa + 0x108, 0x80), write(sa + 0x208, 0x80), write(sa + 4, 1),
        ]

    def test_zoom_missing_images(self):
        self.run_bus([*self.zoom_start(), step(100000), read(0xf35c0104, 0x80),
                      read(0xf35c0204, 0), read(0xf35c0004, 0),
                      step(16666667), read(0x83e81bcc, 0)], audio=True, zoom_idle=True)

    def test_zoom_snapshot_validation(self):
        from a7r2_zoom_replay import read_snapshot
        raw = bytearray(0x340)
        for invalid in (raw[:-4], raw, raw + bytes(4)):
            with self.assertRaises(ValueError):
                read_snapshot(invalid)
        raw[0x32c:0x334] = bytes.fromhex("0002504000973940")
        table, share = read_snapshot(raw)
        self.assertEqual((len(table), len(share)), (56, 512))
        for offset in (0x1c8, 0x1f8, 0x1fc, 0x32c, 0x330):
            with self.subTest(offset=offset), self.assertRaises(ValueError):
                bad = raw.copy()
                bad[offset] = 1
                read_snapshot(bad)
        with self.assertRaises(ValueError):
            read_snapshot(raw, stop=True)
        raw[0x194] = raw[0x1c8] = 1
        raw[0x1f8] = 2
        for pos in (0x1d0, 0x1e8):
            raw[pos:pos + 8] = bytes.fromhex("00082fbd00180300")
        self.assertEqual(read_snapshot(raw, stop=True)[1], raw[:512])
        for offset in (0x194, 0x1c4, 0x1c8, 0x1d0, 0x1ec, 0x1f8, 0x1fc):
            bad = raw.copy()
            bad[offset] ^= 1
            with self.subTest(offset=offset), self.assertRaises(ValueError):
                read_snapshot(bad, stop=True)

    @unittest.skipUnless(os.environ.get("A7R2_SABIN"), "optional local 4.01 SABIN inputs")
    def test_zoom_idle_with_local_images(self):
        directory = Path(os.environ["A7R2_SABIN"])
        bank, sa, period = 0x83e81bcc, 0xf35c0000, 16666667

        def load():
            for addr, name in [(0x905e8000, "sa_zima_startup_minna1"),
                               (0xc0500000, "sa_integenc"), (0xc0399500, "sa_zoom_nr")]:
                data = (directory / (name + ".bin")).read_bytes()
                for i in range(0, len(data), 4096):
                    chunk = data[i:i + 4096]
                    yield f"write {addr+i:#x} {len(chunk):#x} 0x{chunk.hex()}", None

        def sequence():
            yield from load()
            yield from self.zoom_start()
            yield step(100000)
            yield read(sa + 4, 1)
            yield read(sa + 0x104, 0x80)
            yield read(sa + 0x204, 0x80)
            yield write(sa + 0x104, 0x80)
            yield read(sa + 0x204, 0x80)
            yield write(sa + 0x204, 0x80)
            yield step(period - 1)
            yield read(bank, 0)
            yield step(1)
            yield read(bank, 1)
            yield step(period)
            yield read(bank, 0)
            yield read(sa + 0x104, 0)
            yield read(sa + 0x204, 0)
            yield read(0x83e81be0, 0)
            yield read(0x83e81be4, 0)
            for addr, value in [(0x83e81bc8, 1), (0x83e81bf8, 2), (0x83e81bfc, 1),
                                (0x83e81d30, 0), (sa + 4, 0), (sa, 0)]:
                yield from self.zoom_start()
                yield step(100000)
                yield read(sa + 4, 1)
                yield read(sa + 0x204, 0x80)
                yield write(sa + 0x204, 0x80)
                yield write(addr, value)
                yield step(period)
                yield read(bank, 0)
                yield read(addr, value)
                yield write(addr, 0)
                yield step(period)
                yield read(bank, 0)
            yield write(0xc0399500 + 1024, 0x12345678)
            yield from self.zoom_start()
            yield step(100000)
            yield read(sa + 0x204, 0)
            yield read(sa + 4, 0)
            yield step(period)
            yield read(bank, 0)
        self.run_bus(sequence(), audio=True, zoom_idle=True)
        self.run_bus([*load(), *self.zoom_start(), step(100000), read(sa + 4, 0),
                      step(period), read(bank, 0)], audio=True)

    def test_rc_mdma_two_frame_ring(self):
        # Synthetic descriptor list with a sentinel in the following frame.
        unit, ram = 0xf0103000, 0x81000000

        def sequence():
            for k, bank in [(0, 0xf3880000), (2, 0xf3980000)]:
                ch = unit + 0x100 + 32 * k
                payload = ram + 0x4000
                strips = [(0xd024, 5), (0xe024, 5), (0x44, 1), (0xb000, 28)]
                frame = [(0x6018, 1), (0x7010, 121)] + strips * 31
                yield write(payload, 0x12345678)
                yield write(payload + 0x14, 0x22803)
                yield write(payload + 0x214, 0x20803)
                yield write(payload + 0x400, 0xdeadbeef)
                for i, (off, words) in enumerate(frame + [(0x6018, 1)]):
                    item = ram + 16 * i if i else ch
                    src = payload
                    if i == len(frame) - 1:
                        src += 0x200  # final strip
                    elif i == len(frame):
                        src += 0x400  # next frame
                    link = ram + 16 * ((i + 1) % (len(frame) + 1))
                    for j, val in enumerate([src, bank + off, link, 0xe489000 | words]):
                        yield write(item + 4 * j, val)
                yield write(ch + 16, 1)
                yield read(unit, 1 << k)
                yield read(unit + 12, 0)
                yield read(ch + 16, 0)
                yield read(ch + 4, bank + 0xb000)
                yield read(ch + 8, ram + 16 * len(frame))
                yield read(bank + 0x6018, 0x12345678)
                yield read(bank + 0xb014, 0x20803)
                yield write(unit + 8, 1 << k)
                yield read(unit, 0)
        self.run_bus(sequence(), still=True)

    def test_rc_iib_frame_consumption(self):
        # Small two-frame list. A second SPICA request must be needed
        # to advance to frame 2, even with a valid tail link.
        unit = 0xf0103000

        def sequence():
            for side in (0, 1):
                bank = 0xf3880000 + side * 0x100000
                chan = unit + 0x100 + side * 64
                status = bank + 0x1000
                spica = 0xf3811200 + side * 0x100000
                ctrl = 0x20803 + (side << 16)
                head = 0x81000000 + side * 0x10000
                data = head + 0x1000
                for frame in (0, 1):
                    src = data + frame * 0x200
                    yield write(src, 10 + frame)
                    yield write(src + 0x14, ctrl)
                    yield write(src + 0x18, 0x60000000 + 3712 * side)
                    yield write(src + 0x1c, 3968)
                    yield write(src + 0x20, 3712)
                    yield write(src + 0x24, 2159)
                    for i, (off, words) in enumerate([(0x6018, 1), (0x7010, 121),
                                                      (0xd024, 5), (0xe024, 5),
                                                      (0x44, 1), (0xb000, 28)]):
                        index = 6 * frame + i
                        item = head + index * 16 if index else chan
                        link = head + 16 * (index + 1) if index < 11 else 0
                        for j, val in enumerate([src, bank + off, link, words]):
                            yield write(item + 4 * j, val)
                yield write(chan + 16, 1)
                yield read(bank + 0x6018, 10)
                yield write(spica + 0x20, 0x60000000)
                yield write(spica + 0x24, 3968 * 2160 - 4)
                yield write(spica, ctrl)
                yield step(2000000)
                yield read(status, 0)
                yield write(spica + 0x24, 3968 * 2160)
                yield write(spica, ctrl ^ 0x10000)
                yield step(2000000)
                yield read(status, 0)
                for expected, marker in [(0x1000, 10), (0x1000, 11), (0, 11)]:
                    yield write(spica, ctrl)
                    yield step(1999999)
                    yield read(status, 0)
                    yield step(1)
                    yield read(status, expected)
                    yield read(bank + 0x6018, marker)
                    if marker == 10:
                        # Do not coalesce an unacknowledged event with frame 2.
                        yield write(spica, ctrl)
                        yield step(2000000)
                        yield read(bank + 0x6018, marker)
                    yield write(status, 0x1000)
                # A stop invalidates a fresh list before the consumer runs.
                for j, val in enumerate([data, bank + 0x6018, head + 16, 1]):
                    yield write(chan + j * 4, val)
                yield write(chan + 16, 1)
                yield write(chan + 16, 0)
                yield write(spica, ctrl)
                yield step(2000000)
                yield read(status, 0)
                # A valid transport with incomplete output geometry
                # must not signal a complete RC image.
                yield write(data + 0x1c, 3964)
                yield write(data + 0x20, 3716)
                for j, val in enumerate([data, bank + 0x6018, head + 16, 1]):
                    yield write(chan + j * 4, val)
                yield write(chan + 16, 1)
                yield write(spica, ctrl)
                yield step(2000000)
                yield read(status, 0)
                yield read(unit + 12, 0)
        self.run_bus(sequence(), still=True)

    def test_rc_mdma_missing_delimiter(self):
        # A cyclic strip group with bit 13 stuck must stop with an error.
        unit, ch = 0xf0103000, 0xf0103100
        head, src = 0x81000000, 0x81001000
        commands = [write(src + 0x14, 0x22803)]
        for i, (off, words) in enumerate([(0x6018, 1), (0x7010, 121),
                                         (0xd024, 5), (0xe024, 5),
                                         (0x44, 1), (0xb000, 28)]):
            item = head + i * 16 if i else ch
            link = head + (i + 1 if i < 5 else 2) * 16
            for j, val in enumerate([src, 0xf3880000 + off, link, words]):
                commands.append(write(item + j * 4, val))
        commands += [write(ch + 16, 1), read(unit + 12, 1), read(unit, 0),
                     read(ch + 16, 0), read(0xf3881000, 0)]
        self.run_bus(commands, still=True)

    def test_rc_mdma_invalid_and_ordinary(self):
        unit, ch, ram = 0xf0103000, 0xf0103100, 0x81000000
        head = [write(ch, ram), write(ch + 4, 0xf3886018), write(ch + 12, 1)]
        commands = [write(ram, 1234)]
        for link in [ram + 1, 0xbffffff8, unit, ram + 16]:
            # The aligned DDR link tries to direct the second item off-bank.
            commands += [write(ram + 16, ram), write(ram + 20, 0xf3987010),
                         write(ram + 28, 121)] + head + [
                write(ch + 8, link), write(ch + 16, 1), read(ch + 16, 0),
                read(unit, 0), read(unit + 12, 1), read(0xf3987010, 0),
                write(unit + 16, 1), read(unit + 12, 0)]
        commands += [write(ch, ram), write(ch + 4, ram + 4), write(ch + 8, ram + 16),
                     write(ch + 12, 1),
                     write(ch + 16, 1), read(ram + 4, 1234), read(unit, 1),
                     read(unit + 12, 0), read(ch + 8, ram + 16)]
        self.run_bus(commands, still=True)
        self.run_bus(head + [write(ch + 8, unit), write(ch + 16, 1),
                             read(unit, 1), read(unit + 12, 0)])

    def test_sd_uhs_switch(self):
        base = 0xf0300000
        status, enable = base + 0x118, base + 0x11c
        voltage = ("writew 0xf030003e 8", None)
        clock = ("writew 0xf030002c 5", None)
        self.run_bus([
            read(base + 0x44, 1), ("writew 0xf030011c 3", None), read(enable, 3),
            voltage, step(4999999), read(status, 0), step(1), read(status, 1),
            write(status, 2), read(status, 1), ("writew 0xf0300118 1", None),
            read(status, 0), clock, step(999999), read(status, 0), step(1),
            read(status, 2), write(status, 2), read(status, 0),
            write(base + 0x2c, 1), clock, step(2000000), read(status, 0),
            write(base + 0x3c, 0), voltage, step(1000),
            ("writeb 0xf030002f 1", None), step(6000000),
            read(status, 0), read(enable, 0),
            voltage, step(1000), write(base + 0x3c, 0), step(6000000),
            read(status, 0),
        ], uhs=True)
        self.run_bus([read(base + 0x44, 0), write(enable, 3),
                      voltage, step(6000000), read(status, 0)])

    def test_sd_uhs_tuning(self):
        base = 0xf0300000
        rca = []

        def command(index, arg=0, flags=0x1a, mode=0):
            return [write(base + 8, arg),
                    write(base + 12, index << 24 | flags << 16 | mode)]

        def remember(result):
            rca.append(int(result, 0) & 0xffff0000)
            self.assertNotEqual(rca[0], 0)

        def sequence():
            yield write(base + 0x28, 0xf00)
            yield write(base + 0x2c, 7)
            yield from command(0, flags=0)
            yield from command(8, 0x1aa)
            yield read(base + 0x10, 0x1aa)
            yield from command(55)
            yield from command(41, 0x41ff8000, 2)
            yield from command(11)
            yield write(base + 0x2c, 3)
            yield ("writew 0xf030003e 8", None)
            yield step(5000000)
            yield read(base + 0x118, 1)
            yield write(base + 0x118, 1)
            yield write(base + 0x2c, 7)
            yield step(1000000)
            yield read(base + 0x118, 2)
            yield from command(2, flags=9)
            yield from command(3)
            yield read(base + 0x10, remember)
            yield from command(7, rca[0], 0x1b)
            yield write(base + 4, 64)
            yield write(base + 0x34, 0x20)
            yield ("writew 0xf030003e 0xca", None)
            yield from command(19, flags=0x3a, mode=0x10)
            yield read(base + 0x30, 0x20)
            yield ("readw 0xf030003e", 0x8a)
            yield write(base + 0x30, 0x20)
            yield from command(13, rca[0])
            yield read(base + 0x10, lambda value:
                       self.assertEqual((int(value, 0) >> 9) & 15, 4))

        self.run_bus(sequence(), uhs=True, card=True)

    def test_sio4(self):
        # SIO4 length is bytes minus one. The emulated CPU reads a complete
        # reply from the same window immediately after starting the transfer.
        base = 0xf2405800
        fifo = base + 0x100
        ops = []

        def xfer(data, expected):
            self.assertEqual(len(data), len(expected))
            ops.extend([write(base, 0x80000000),
                        write(base + 12, (len(data) - 1) << 24)])
            for i in range(0, len(data), 4):
                ops.append(write(fifo + i, int.from_bytes(data[i:i+4], "little")))
            ops.append(write(base, 0x20000000))
            for i in range(0, len(data), 4):
                ops.append(read(fifo + i, int.from_bytes(expected[i:i+4], "little")))

        xfer(bytes.fromhex("390a3f0400f0f700"), bytes.fromhex("ff7f0000000000aa"))
        xfer(bytes.fromhex("390e000000003601"), bytes(8))
        # Full-duplex sum appears one packet later. 0xfffe + 0x1234 wraps.
        # Last word brings the packet XOR to 0x0f0f, excluded from the sum.
        xfer(bytes.fromhex("390f54000001fffe12348fcb"), bytes(12))
        xfer(bytes.fromhex("390f54020001000301016301"),
             bytes.fromhex("000000001232000000000000"))
        xfer(bytes.fromhex("390d000410002606"), bytes.fromhex("0000004013360000"))
        xfer(bytes.fromhex("390e000000003601"), bytes.fromhex("0000004000000000"))
        for cmd, mode in [(5, 0x30), (6, 0x40), (7, 0x11), (8, 0x40), (8, 0x11)]:
            tx = bytearray(100)
            tx[:6] = bytes([0x39, cmd, cmd, 0, 0, mode])
            rx = bytearray(100)
            rx[2] = cmd
            rx[28] = mode if cmd == 8 else 0
            rx[98:100] = bytes([0x0f ^ cmd ^ rx[28], 0x0f])
            xfer(tx, rx)
        self.run_bus(ops)

    def test_caif(self):
        # A7R2 4.01 single shot, empty mount. Drive the same GPIO latches
        # and SIO transfer sizes as the camera. No actual NAND required.
        port = 0xf2910700
        request = 0xf2910310
        strobe = 0xf2910010
        ops = [write(port + 0x44, 1 << 16), read(port + 0x10, 1 << 16),
               step(19999999), read(request, 0), step(1),
               read(request, 1 << 17), read(strobe, 0x3f02), step(200000),
               read(strobe, 0x2f02)]

        def transfer(n, channel=3, value=0):
            base = 0xf2405000 + channel * 0x200
            ops.extend([write(base, 0x80000000), write(base + 12, (n - 1) << 24),
                        write(base + 0x100, value), write(base, 0x20000000)])

        def packet(cmd, size, delay, poll=False):
            if delay:
                ops.extend([step(delay * 1000000), read(request, 1 << 17)])
            transfer(8)
            ops.extend([read(0xf2405700, 0x300 | cmd << 16 | int(poll) << 25),
                        read(0xf2405704, size), step(200000), step(1800000)])
            transfer(2, channel=0)  # unrelated SIO traffic must not consume data
            for i in range(0, size, 128):
                transfer(min(128, size - i), value=0xabab)
                ops.append(read(0xf2405700, 0xabab if poll else 0))
            ops.append(step(200000))

        packet(0, 11, 0)
        packet(1, 31, 30, True)
        packet(2, 75, 30)
        packet(10, 2, 30)
        ops.extend([write(port + 0x44, 1 << 15), step(10000000),
                    read(strobe, 0x12f02), step(10000000), read(strobe, 0x2f02)])
        packet(3, 2, 50)
        ops.extend([write(port + 0x48, 0x18000), read(port + 0x10, 0),
                    write(port + 0x44, 1 << 13), step(5000000),
                    read(strobe, 0x12f02), step(10000000), read(strobe, 0x2f02)])
        packet(5, 1536, 5)
        packet(12, 6, 80)
        ops.append(read(request, 0))
        transfer(128, value=0x21)
        ops.append(read(0xf2405700, 0x20))
        self.run_bus(ops, submicro=True)

    def test_dfe(self):
        self.run_bus([
            read(EOI, 0xffffffff), write(P2S + 0x908, 1), write(P2S + 0x1908, 1),
            step(49999), read(P2S + 0x908, 1), read(EOI, 0xffffffff),
            step(1), read(P2S + 0x908, 0), read(EOI, 0),
            write(EOI, 0), read(EOI, 0), write(P2S + 0x904, 1), read(EOI, 1),
            write(P2S + 0x1904, 1), read(EOI, 0xffffffff),
            write(P2S + 0x800, 2), write(P2S + 0x808, 1), step(60000),
            read(EOI, 0xffffffff), write(P2S + 0x808, 0), write(P2S + 0x808, 1),
            read(P2S + 0x908, 1), step(50000), read(EOI, 0),
            write(P2S + 0x904, 1), step(50000), read(EOI, 0xffffffff),
            write(0xfc0f0044, 1), read(0xfc0f0048, 1),
            write(0xfc0f0044, 0), read(0xfc0f0048, 0),
        ])

    def test_movie_monitor(self):
        left, right = 0xf3850000, 0xf3950000
        buf, other = 0xb2800000, 0x99800000
        end = buf + 540 * 3840

        def setup(p, addr):
            return [write(p + 0x24, 1984), write(p + 0x28, 2160),
                    write(p + 0x2c, 1984), write(p + 0x30, 540),
                    write(p + 0x420, addr - 0x80000000),
                    write(p + 0x4a4, other - 0x80000000), write(p + 0x500, 1)]

        ops = [write(end, 123), write(other, 456), *setup(left, buf),
               step(1000000), read(buf, 0xbf80bf80), read(buf + 1920, 0),
               *setup(right, buf + 1920), step(1000000),
               read(buf + 1920, 0x4f804f80), read(end - 4, 0x10801080),
               read(end, 123), read(other, 456), *setup(left, 0xbfff0000),
               step(1000000), read(0xbfff0000, 0), *setup(left, end),
               write(left + 0x28, 1080), step(1000000), read(end, 123)]
        self.run_bus(ops, still=True)
        self.run_bus([*setup(left, buf), step(1000000), read(buf, 0)])

    def test_movie_sgc(self):
        starts = [0xfc0a1000 + bank + off for bank in (0, 0x1000)
                  for off in (0x210, 0x310, 0x610, 0x710)]
        self.run_bus([
            write(0xfc0a0110, 3), *[write(a, 0x101) for a in starts],
            *[read(a, 0x101) for a in starts], step(50000000),
            *[read(a, 0x100) for a in starts], read(0xfc0a0110, 3),
        ])

    def test_still_path_irq(self):
        status, enable = 0xfc0a0014, 0xfc0a0018
        self.run_bus([
            write(enable, 0x02180000), write(PIG + 0x220, (749 << 16) | 1919),
            write(PIG + 0x210, 0x101), step(40000000), read(status, 0),
            write(PIG + 0x210, 0), write(PIG + 0x210, 1), step(39999999),
            read(EOI, 0xffffffff), step(1), read(EOI, 9), read(status, 0x02180000),
            write(status, 0x2000000), read(status, 0x180000), read(EOI, 9),
            write(enable, 0), read(EOI, 0xffffffff), write(enable, 0x180000),
            write(P2S + 0x908, 1), step(50000), read(EOI, 0),
            write(P2S + 0x904, 1), read(EOI, 9), write(EOI, 9), read(EOI, 9),
            write(status, 0x180000), read(EOI, 0xffffffff), read(status, 0),
            write(enable, 0x01000000), write(PIG + 0x210, 0x101),
            step(40000000), read(EOI, 9), read(status, 0x01000000),
            write(status, 0x01000000), read(EOI, 0xffffffff),
        ])

    def test_idt_events(self):
        status, enable, run = 0xf302042c, 0xf3020444, 0xf3020c00
        self.run_bus([
            read(enable, 0), write(run, 1), step(99999), read(status, 0),
            step(1), read(status, 0x01000001), step(5000000),
            read(status, 0x01000001), write(status, 0x0100003f),
            read(status, 0x02000100), read(run, 0), write(status, 0x02003f00),
            read(status, 0), write(run, 1), step(100000),
            write(status, 0x0100003f), read(status, 0), step(5000000),
            read(status, 0x02000100), read(run, 0),
        ])

    def test_opd_grid(self):
        opd = 0xf3030000
        dst = 0xb0010000
        grid = dst + 0x1ec
        end = grid + 9 * 11 * 12
        self.run_bus([
            write(opd + 0x17d4, dst), write(grid - 4, 0x1234), write(end, 0x4321),
            write(opd + 0x108, 255), write(opd + 0x148, 255), write(opd + 0x308, 255),
            write(opd + 12, 3), step(1000000), read(grid, 0),  # live view
            write(opd + 0x208, 255), write(opd + 12, 3), step(999999), read(grid, 0),
            step(1), read(grid, 1024), read(grid + 4, 0x80000), read(end - 12, 1024),
            read(end - 4, 0x80000), read(grid - 4, 0x1234), read(end, 0x4321),
            write(opd + 0x17d4, 0xbffffe00), write(opd + 12, 3), step(1000000),
            read(0xbfffffec, 0),
        ])

    def test_iif1(self):
        # Independent IIF1 generators, ARM 4.01 reads SGC3 at 0xf3121410.
        # Exercise E0817 cases including cancellation during a mode change.
        a, b, c = (PIG + off for off in (0x1210, 0x1310, 0x1410))
        self.run_bus([
            write(PIG + 0x410, 1), write(a + 16, (99 << 16) | 359),
            write(c + 16, 0x04031550), write(a, 1), write(b, 1), write(c, 1),
            step(999999), read(a, 1), read(b, 1), read(c, 1),
            step(1), read(a, 0), read(a + 8, 0x3fff3fff),
            write(b, 0x101), step(3999999), read(c, 1), read(PIG + 0x410, 1),
            step(1), read(c, 0), read(PIG + 0x410, 0), read(b, 0x101),
            write(b - 16, 0), read(b, 0x100), write(c, 1), write(c - 16, 0),
            read(c, 0), write(b, 1), step(5000000), read(b, 0),
            read(PIG + 0x48, 0), read(PIG + 0x4c, 0),
        ])

    def test_hdmac(self):
        a = 0xfc01d030
        self.run_bus([
            write(a + 4, 0xa180000), write(a, 0xa0801fff), step(19999),
            read(EOI, 0xffffffff), step(1), read(EOI, 6), read(a, 0x20801fff),
            read(a + 4, 0xa1d0000), write(a + 4, 0), read(EOI, 0xffffffff),
            write(a, 0x80000000), write(a, 0), step(20000), read(a + 4, 0),
        ])

    def test_still_devices(self):
        z = 0xf3810000
        p = 0xf3850000
        self.run_bus([
            write(z + 0x18, 0x11010), write(z + 0x20, 1), write(p + 0x500, 1),
            step(499999), read(z + 0x10, 0), step(1), read(z + 0x10, 0x10),
            write(z + 0x14, 0x10), read(z + 0x10, 0), read(p + 0x610, 0),
            step(500000), read(z + 0x10, 0x1000), read(z + 0x20, 0),
            read(p + 0x610, 1), write(p + 0x610, 1), read(p + 0x610, 0),
            read(z + 0x100010, 0), read(p + 0x100610, 0),
        ])

    def test_zima(self):
        sa, desc, report = 0xf34b0000, 0x8a000000, 0x8a001000
        boot = [write(sa, 1), write(sa + 0x108, 0x80), write(sa + 4, 1), step(100000)]
        self.run_bus(boot + [read(sa + 0x104, 1)])
        self.run_bus(boot + [
            read(sa + 0x104, 0x80), write(sa + 0x104, 0x80),
            write(desc + 0x5c, report - 0x80000000),
            write(sa + 0x150, 0xa5001300), write(sa + 0x154, desc),
            write(sa + 12, 0x10000), write(sa + 0x154, 0), step(99999),
            read(sa + 0x144, 0), read(report + 4, 0), step(1),
            read(sa + 0x144, 1), read(report + 4, 1), read(sa + 12, 0),
            read(sa + 0x104, 0), read(sa + 0x204, 0),
        ], still=True)

    def test_jpeg_preview(self):
        # A 4.01 screennail starts 0x6f bytes into the encoder buffer.
        # Guest code copies through the reported end, including EOI.
        sa, desc, report = 0xf34b0000, 0x8a000000, 0x8a001000
        scan, dst = 0x8a002000, 0x8a004000
        offset = 0x6f
        data = bytearray()

        def collect(value):
            data.extend(bytes.fromhex(value.removeprefix("0x")))

        def commands():
            yield write(sa, 1)
            yield write(sa + 0x108, 0x80)
            yield write(sa + 4, 1)
            yield step(100000)
            yield write(sa + 0x104, 0x80)
            yield write(desc + 4, offset)
            yield write(desc + 0x18, 10)
            yield write(desc + 0x1c, 120)
            yield write(desc + 0x20, 160)
            yield write(desc + 0x44, scan - 0x80000000)
            yield write(desc + 0x48, 8192)
            yield write(desc + 0x5c, report - 0x80000000)
            for i in range(0x80, 0x100, 4):
                yield write(desc + i, 0x10101010)
            yield write(sa + 0x150, 0x01001600)
            yield write(sa + 0x154, desc)
            yield write(sa + 12, 0x10000)
            yield step(100000)
            yield read(report + 4, 1)
            yield (f"read {report + 8:#x} 4", collect)
            end = int.from_bytes(data, "little")
            self.assertTrue(offset + 2 < end <= 8192, end)
            data.clear()
            yield (f"read {scan:#x} {end:#x}", collect)
            self.assertEqual(data[:offset], bytes(offset))
            self.assertEqual(data[-2:], b"\xff\xd9")
            yield write(desc + 0x34, scan - 0x80000000)
            yield write(desc + 0x44, dst - 0x80000000)
            yield write(desc + 0x20, 192)
            for size in (end - offset, end):
                yield write(sa + 0x144, 1)
                yield write(desc + 0x38, size)
                yield write(sa + 0x150, 0x01001100)
                yield write(sa + 12, 0x10000)
                yield step(100000)
                yield read(sa + 0x144, 1)
                if size < end:
                    yield read(dst, 0)
                else:
                    yield read(dst + 320, 0)  # pitch padding
                    data.clear()
                    yield (f"read {dst + 384 * 20:#x} 320", collect)
                    self.assertGreater(len(set(data)), 10)

        self.run_bus(commands(), still=True)

    def test_movie_preview_geometry(self):
        # 4.01 sends both movie JPEG requests on SA1. Width is in MCUs.
        sa, desc, report = 0xf34b0000, 0x8a000000, 0x8a001000
        scan, capacity, offset = 0x8a002000, 0x40000, 0x6f

        def commands():
            yield write(sa, 1)
            yield write(sa + 0x108, 0x80)
            yield write(sa + 4, 1)
            yield step(100000)
            yield write(sa + 0x104, 0x80)
            yield write(desc + 4, offset)
            yield write(desc + 0x44, scan - 0x80000000)
            yield write(desc + 0x48, capacity)
            yield write(desc + 0x5c, report - 0x80000000)
            for i in range(0x80, 0x100, 4):
                yield write(desc + i, 0x10101010)
            for cols, height, pitch, supported in [(80, 720, 1920, True),
                                                    (10, 120, 160, True),
                                                    (120, 720, 1920, False)]:
                yield write(report + 4, 0)
                yield write(report + 8, 0)
                yield write(desc + 0x18, cols)
                yield write(desc + 0x1c, height)
                yield write(desc + 0x20, pitch)
                yield write(sa + 0x150, 0x01001400)
                yield write(sa + 0x154, desc)
                yield write(sa + 12, 0x10000)
                yield step(100000)
                yield read(report + 4, int(supported))
                if supported:
                    data = bytearray()
                    yield (f"read {report + 8:#x} 4",
                           lambda v: data.extend(bytes.fromhex(v.removeprefix("0x"))))
                    end = int.from_bytes(data, "little")
                    self.assertTrue(offset + 2 < end <= capacity, end)
                    yield (f"read {scan + end - 2:#x} 2",
                           lambda v: self.assertEqual(v.removeprefix("0x").lower(), "ffd9"))
                yield write(sa + 0x144, 1)

        self.run_bus(commands(), still=True)

    def test_audio_ring(self):
        base = 0xbd2f0800
        for ch in (0xf3421000, 0xf3421400):
            start = [write(ch, base), write(ch + 4, 256), write(ch + 12, base + 128),
                     write(ch + 0x30, 0x7c), write(ch + 0x2c, 1), write(ch + 0x38, 1)]
            self.run_bus([
                write(base, 1), write(base + 64, 2), write(base + 128, 3),
                *start, read(ch + 0x1c, 1), step(500000), read(ch + 0x14, base + 220),
                read(base, 1), read(base + 128, 0), step(500000),
                read(ch + 0x14, base + 60), read(base, 0), read(base + 64, 2),
                step(1000000), read(ch + 0x14, base + 252), read(base + 64, 0),
                write(ch + 0x30, 0x0c), write(ch + 0x2c, 1), step(2000000),
                read(ch + 0x1c, 0), read(ch + 0x14, base + 252),
                write(ch + 0x30, 0x7c), write(ch, 0xbfffffc0),
                write(ch + 12, 0xbfffffc0), write(ch + 0x38, 1), read(ch + 0x1c, 0),
                write(ch, base), write(ch + 12, base - 4),
                write(ch + 0x38, 1), read(ch + 0x1c, 0),
            ], pcm=True)
            self.run_bus([*start, step(1000000), read(ch + 0x14, 0)])

    def test_audio_boot(self):
        sa = 0xf35c0000
        start = [write(sa, 1), write(sa + 8, 0x80000000),
                 write(sa + 0x30, 0x105e8200), write(sa + 0x108, 0x80),
                 write(sa + 0x208, 0x80), write(sa + 0x150, 0x3e81d00),
                 write(sa + 4, 1), step(100000)]
        self.run_bus(start + [read(sa + 0x104, 1), read(sa + 0x204, 0)])
        self.run_bus(start + [read(sa + 0x104, 0x80), read(sa + 0x204, 0),
                              write(sa + 0x104, 0x80), write(sa + 0x108, 0xff),
                              write(sa + 4, 1), step(100000), read(sa + 0x104, 1)],
                     audio=True)

    def test_craw2(self):
        # FE1 ch0 in a 4.01 RAW+J exposure. Use an alternate DDR buffer.
        base = 0x90000000
        end = base + 8000 * 5320
        ch = 0xf3102200

        def arm(x, width, stride=8000, lines=5320, addr=base, ctrl=3):
            return [write(ch + 32, addr + x), write(ch + 36, width),
                    write(ch + 40, stride - width), write(ch + 44, lines - 1),
                    write(ch, ctrl), write(PIG + 0x1210, 1), step(66000000),
                    read(ch, ctrl & ~1)]

        # Independent cRAW2 decode of one 16-sample block (E0822).
        def samples(value):
            word = int.from_bytes(bytes.fromhex(value.removeprefix("0x")), "little")
            hi, lo = word & 2047, (word >> 11) & 2047
            high, low = (word >> 22) & 15, (word >> 26) & 15
            self.assertNotEqual(high, low)
            shift = max(0, (hi - lo).bit_length() - 7)
            delta = word >> 30
            for i in range(16):
                if i == high:
                    yield hi
                elif i == low:
                    yield lo
                else:
                    yield lo + ((delta & 127) << shift)
                    delta >>= 7

        def block(row, x, code):
            addr = base + 8000 * row + x
            return (f"read {addr:#x} 16",
                    lambda v: self.assertEqual(list(samples(v)), [code] * 16))

        first = arm(0, 8000, 24000, 1774)
        self.run_bus(first + [read(base, 0)])  # opt-in only
        ops = [write(end, 0x12345678), write(base - 4, 0xabcdef01)]
        ops += arm(0, 8000, addr=0xbff00000) + [read(0xbff00000, 0)]
        ops += arm(0, 8000, ctrl=0x803) + arm(0, 8000, lines=1)
        ops += [read(base, 0)] + first
        ops += [block(0, 0, 1768), read(base + 8000, 0), block(3, 0, 1768)]
        for x, width in [(6304, 1664), (4192, 2240), (0, 2208), (2048, 2272)]:
            ops += arm(x, width)
        ops += [block(1, 0, 1768), block(1, 2512, 1768), block(1, 5504, 256),
                block(2, 5504, 1768), block(2, 6496, 256), block(5319, 7936, 256),
                read(base + 8000 + 7968, 0), read(end, 0x12345678),
                read(base - 4, 0xabcdef01)]
        self.run_bus(ops, still=True)
        # A different, constant red source: only even rows / even pixels light up.
        self.run_bus(first + [block(0, 0, 1768), block(0, 16, 256),
                              block(3, 0, 256), block(3, 16, 256)],
                     still=True, source=b"P6\n# red\n1 1\n255\n\xbf\0\0")

    def test_frame(self):
        self.run_bus([
            write(0xf340202c, 216000), write(0xfc0a1110, 3), write(0xfc099110, 1),
            write(0xfc0a1120, 5), step(33367000), read(0xf3402098, 1),
            read(0xfc0a1110, 2), read(0xfc099110, 0), read(0xfc0a1120, 5),
            write(0xfc0a2210, 1), step(39999999), read(0xfc0a2210, 1),
            step(1), read(0xfc0a2210, 0), read(0xf3402098, 2),
        ])

    def test_raster(self):
        self.run_bus([
            write(PIG + 0x220, (749 << 16) | 1919), write(PIG + 0x210, 1),
            write(PIG + 0x410, 1), step(4999999), read(PIG + 0x410, 1),
            step(1), read(PIG + 0x410, 0),
            write(PIG + 0x410, 1), step(1000000), write(PIG + 0x410, 0),
            step(1000000), write(PIG + 0x410, 1), step(3000000), read(PIG + 0x410, 1),
            step(2000000), read(PIG + 0x410, 0), step(27999999), read(PIG + 0x4c, 0),
            step(1), read(PIG + 0x4c, 1), read(PIG + 0x210, 0),
        ])

    def test_luma_and_adc(self):
        rc = 0xf3881380
        self.run_bus([
            read(0xf2407040, 696), read(0xf2407014, 1023),
            write(rc + 0x20, 0x38f34000), write(rc + 0x24, 8), write(rc + 0x28, 8),
            write(rc + 0x2c, 1), write(rc, 1), step(2000000),
            read(0xb8f34000, 0x7086aabf), read(0xb8f34008, 0), read(0xb8f34010, 0x7086aabf),
            write(rc + 0x20, 0x3ffffff8), write(rc, 1), step(2000000),
            read(0xbffffff8, 0),
        ])

    def test_short_raster_and_legacy_p2s(self):
        p = 0xf3c00000
        self.run_bus([
            write(PIG + 0x420, (99 << 16) | 359), write(PIG + 0x410, 1),
            step(999999), read(PIG + 0x410, 1), step(1), read(PIG + 0x410, 0),
            write(p + 0x800, 2), write(p + 0x808, 1), write(p + 0x808, 0),
            write(p + 0x808, 1), step(50000), read(p + 0x904, 0),
            write(p + 0x908, 1), step(50000), read(p + 0x904, 1), read(EOI, 0xffffffff),
        ])


def read(addr, expected):
    return f"readl {addr:#x}", expected


def write(addr, value):
    return f"writel {addr:#x} {value:#x}", None


def step(ns):
    return f"clock_step {ns}", None


if __name__ == "__main__":
    unittest.main()

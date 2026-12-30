#!/usr/bin/env python3
"""A7R2 front-end regressions. No NAND, camera or proprietary image needed."""
import binascii
import os
from pathlib import Path
import subprocess
import sys
import tempfile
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
                uhs=False, pcm=False, card=False):
        # qtest drives virtual time. No TCG CPUs are running to ack the VD gate.
        with tempfile.TemporaryDirectory() as tmp:
            kernel = Path(tmp) / "empty"
            kernel.write_bytes(bytes(4096))
            machine = "sony-a7r2,research-hle=on"
            if uhs:
                machine += ",sd-uhs-u3=on"
            if pcm:
                machine += ",audio-capture=on"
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
                        self.assertTrue(result.startswith("OK"), (cmd, result))
                        if callable(expected):
                            expected(result.split()[1])
                        elif expected is not None:
                            self.assertEqual(int(result.split()[1], 0), expected, cmd)
                finally:
                    vm.terminate()
                    vm.wait(timeout=5)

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

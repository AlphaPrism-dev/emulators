#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Synthetic Beaune header tests and optional offline 4.01 replay."""
import contextlib
import io
import json
import os
from pathlib import Path
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest import mock
from types import SimpleNamespace

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from a7r2_beaune_avc import (BLOCKS, COLUMNS, CUTS, START, AvcProbe, Picture, adapt_slice,
                            first_block, idr_header, transfer_frames, unpack_nals)
from a7r2_beaune_link import (CAP_CLOCK, CAP_INPUT, HALT, PARAM_BASE, PENDING, PENDING_HI,
                              check_boot, pause_for_picture, serve, vdo_packets)
from a7r2_beaune_replay import HANDOFF, IMAGES, load_image, replay, transfers
from a7r2_beaune_video import RAM_BASE, Y_BYTES, Scene, destinations


class BeauneBoot(unittest.TestCase):
    @staticmethod
    def fixture(size=8, base=0x80000000, end=264):
        data = bytearray(264)
        struct.pack_into(">6I", data, 16, 256, size, base, end, 0, 0)
        return data + b"EndM"

    @unittest.skipUnless(os.getenv("A7R2_BEAUNE") and os.getenv("A7R2_PREROLL"),
                         "requires private 36-picture PAL playback inputs")
    def test_player_pcm_drain(self):
        from a7r2_beaune_player import VINFO, VIDEO, AUDIO
        from a7r2_beaune_pcm import PcmInput
        root = Path(os.environ["A7R2_PREROLL"])
        files = {addr: (root / name).read_bytes() for addr, name in
                 ((VINFO, "indices.bin"), (VIDEO, "video.bin"), (AUDIO, "pcm.bin"))}
        devices = []
        replay(Path(os.environ["A7R2_BEAUNE"]), 32, workers=True, on_ready=devices.append)
        c, = devices
        c.pcm = PcmInput(c)
        commands = (root / "commands.bin").read_bytes()
        self.assertEqual(len(commands), 7 * 256)
        for offset in range(0, len(commands), 256):
            c.command(commands[offset:offset + 256])
        player = c.player
        self.addCleanup(player.close)
        blocks = []
        player.output.on_samples = blocks.append
        # ARM start, status polls and stop on the measured short-clip schedule.
        schedule = {3: [(0x02060000, 0)], 5: [(0x022A0000, 10), (0x032C0000, 12)],
                    9: [(0x02030000, 0)], 18: [(0x02060000, 0)], 31: [(0x02060000, 0)],
                    32: [(0x02030000, 0)], 44: [(0x032B0000, 53)]}
        results = []
        with contextlib.redirect_stdout(io.StringIO()):
            for tick in range(84):
                for op, param in schedule.get(tick, ()):
                    c.command(struct.pack("<II", op, param) + bytes(248))
                player.pulse()
                results.extend(struct.unpack_from("<I", pkt)[0] for pkt in c.packets)
                c.packets.clear()
                for _ in range(12000):
                    request = player.next_request(b"test")
                    if request is None:
                        break
                    addr, n = struct.unpack_from("<II", request, 8)
                    base = next(a for a, b in files.items() if a <= addr and addr + n <= a + len(b))
                    body = files[base][addr - base:addr - base + n]
                    player.receive(request[8:16] + body.ljust(248, b"\0"))
                else:
                    self.fail("Playback DMA did not drain")
            self.assertEqual(player.displayed, 36)
            self.assertEqual(results.count(0x03220000), 1)
            self.assertFalse(any((op & 0xFFFF0000) == 0x08400000 for op in results))
            self.assertEqual(c.word(0x11000008), (2700 * 48) & 0xFFFF)
            self.assertEqual(blocks, [bytes(5760)] * 48)
            self.assertFalse(player.output.queue)
            c.command(struct.pack("<I", 0x02040000) + bytes(252))
        self.assertEqual(c.packets, [struct.pack("<I", 0x02020000) + bytes(60)])
        self.assertFalse(player.running())

    def test_branch_likely_load(self):
        from a7r2_beaune_link import MipsCore
        for opcode in (20, 21):
            for taken in (False, True):
                regs = {0: 0, 1: int(taken == (opcode == 21)), 2: 123}
                branch = (opcode << 26) | (1 << 21) | 0xFFFD
                slot = (35 << 26) | (2 << 16) | 12
                cpu = SimpleNamespace(mem_read=mock.Mock(return_value=b"\x01\x02\x03\x04"))
                core = SimpleNamespace(read=regs.get, write=regs.__setitem__,
                                       reg=SimpleNamespace(UC_MIPS_REG_0=0, UC_MIPS_REG_PC=40),
                                       word={256: branch, 260: slot}.__getitem__)
                MipsCore.jump_memory(core, cpu, 256, 4, None)
                self.assertEqual(regs[40], 248 if taken else 264)
                self.assertEqual(regs[2], 0x01020304 if taken else 123)
                self.assertEqual(cpu.mem_read.call_count, int(taken))

    def test_playback_pcm_slots(self):
        from a7r2_beaune_pcm import PcmOutput
        pcm = PcmOutput.__new__(PcmOutput)
        pcm.queue = []
        first, second = 0x1FC26400, 0x1FC2F400
        for base, length, count in ((first - 128, 44, 1439), (first, 43, 1439),
                                    (first, 44, 1440)):
            with self.assertRaises(ValueError):
                pcm.enqueue(base, length, count)
        pcm.enqueue(first, 44, 1439)
        pcm.enqueue(second, 44, 1439)
        with self.assertRaises(ValueError):
            pcm.enqueue(first, 44, 1439)
        self.assertEqual(pcm.queue, [first, second])

    def test_vdo_packets(self):
        import zlib
        from a7r2_beaune_decode import FRAME
        pixels = bytes(range(256)) * (FRAME // 256)
        packets = list(vdo_packets(b"test", pixels))
        self.assertEqual(packets[0][:8], b"VDO1test")
        size, decoded = struct.unpack_from("<II", packets[0], 8)
        self.assertEqual(decoded, FRAME)
        self.assertEqual(packets[0][16:], bytes(56))
        compressed = bytearray()
        for block in packets[1:]:
            self.assertLessEqual(len(block), 72 * 1024)
            self.assertEqual(len(block) % 72, 0)
            for i in range(0, len(block), 72):
                self.assertEqual(block[i:i + 8], b"VDATtest")
                compressed.extend(block[i + 8:i + 72])
        self.assertEqual(compressed[size:], bytes(-size % 64))
        self.assertEqual(zlib.decompress(compressed[:size]), pixels)
        for tag, data in ((b"bad", pixels), (b"test", pixels[:-1])):
            with self.assertRaises(ValueError):
                next(vdo_packets(tag, data))

    def test_player_read_framing(self):
        from a7r2_beaune_player import Read
        copied = []
        read = Read(0x50D72000, 250, copied.append)
        with self.assertRaises(ValueError):
            read.receive(bytes(256))
        first = read.request(b"tag1")
        self.assertEqual(first, b"PGETtag1" + struct.pack("<II", 0x50D72000, 248) + bytes(56))
        with self.assertRaises(ValueError):
            read.request(b"tag1")
        for invalid in (bytes(256), first[8:16], first[8:12] + bytes(252)):
            with self.assertRaises(ValueError):
                read.receive(invalid)
        self.assertFalse(read.receive(first[8:16] + bytes(range(248))))
        self.assertEqual(copied, [])
        last = read.request(b"tag1")
        self.assertEqual(struct.unpack_from("<II", last, 8), (0x50D720F8, 2))
        with self.assertRaisesRegex(ValueError, "padding"):
            read.receive(last[8:16] + bytes(247) + b"!")
        self.assertTrue(read.receive(last[8:16] + b"ok" + bytes(246)))
        self.assertEqual(copied, [bytes(range(248)) + b"ok"])
        with self.assertRaises(ValueError):
            read.request(b"tag1")

    def test_video_dma_wrap(self):
        from a7r2_beaune_avc import ring_parts
        self.assertEqual(ring_parts(1000, 64, 1052, [(100, 8), (400, 20)]),
                         ([(100, 1052, 8), (400, 1060, 4), (404, 1000, 16)], 1016))
        self.assertEqual(ring_parts(1000, 64, 1032, [(0, 32)]), ([(0, 1032, 32)], 1000))
        for cursor, length in ((999, 1), (1064, 1), (1000, 0), (1000, 64)):
            with self.assertRaises(ValueError):
                ring_parts(1000, 64, cursor, [(0, length)])

    def test_esp_avc_slots(self):
        from a7r2_beaune_esp import avc_match
        for i, code in enumerate((7, 8, 10, 11)):
            for ref in range(4):
                header = code | (ref << 5)
                self.assertEqual(avc_match(bytes([header])), (i, header))
        self.assertEqual(avc_match(b"\x09\x50"), (15, 0x50))
        for header in (1, 6, 0x41, 0x65, 0x87):
            self.assertEqual(avc_match(bytes([header])), (None, header))
        for data in (b"", b"\x09"):
            with self.assertRaises(ValueError):
                avc_match(data)

    def test_avc_header_bits(self):
        from a7r2_beaune_vlc import Bits
        bits = Bits(bytes.fromhex("a600000301"))
        self.assertEqual(bits.decode(62), (0, 1))
        self.assertEqual(bits.decode(63), (1, 3))
        self.assertEqual(bits.decode(63), (0xFFFFFFFF, 3))
        self.assertEqual(bits.read(25, peek=True), 1)
        self.assertEqual(bits.read(25), 1)
        with self.assertRaises(ValueError):
            bits.read(1)
        with self.assertRaises(ValueError):
            Bits(bytes(5)).decode(62)

    def test_decode_ranges(self):
        from a7r2_beaune_decode import FRAME, Pictures, store_picture
        for stream in (b"", bytes(0xAD0001)):
            with self.assertRaises(ValueError):
                Pictures(stream)
        with mock.patch("subprocess.check_output", return_value=json.dumps({"frames": [
                dict(pkt_pos=1, pkt_size=1, width=3840, height=2160)]})):
            with self.assertRaisesRegex(ValueError, "Discontinuous"):
                Pictures(b"xx")
        with self.assertRaises(ValueError):
            store_picture(None, {}, bytes(FRAME))

    def test_beaune_mes_geometry(self):
        from a7r2_beaune_video import MesGrid, UHD_GRID
        self.assertEqual((UHD_GRID.groups, UHD_GRID.blocks), (0x441E, 0x87F0))
        # The start transition first configures a 1440 x 544 preview.
        self.assertEqual(MesGrid.from_size(1440, 544), MesGrid(90, 34, 24, 10))
        for width, expected in ((720, 24), (721, 12), (2048, 32), (2049, 18)):
            self.assertEqual(MesGrid.from_size(width, 1080).groups_x, expected)
        self.assertEqual(MesGrid.from_size(1920, 1080, frame=False).groups_y, 34)
        for w, h in ((0, 1), (1, -1), (4081, 2160), (3840, 4096)):
            with self.assertRaises(ValueError):
                MesGrid.from_size(w, h)

    def test_beaune_cod_weights(self):
        from a7r2_beaune_video import intra_satd
        from a7r2_beaune_avc import check_cod, cod_weights
        self.assertEqual(intra_satd(bytes([129]) * 256, 128), 128)
        self.assertEqual(intra_satd(bytes([129]) + bytes([128]) * 255, 128), 8)
        self.assertEqual(cod_weights([0] * 135), (1,) * 8)
        rows = [0] * 135
        rows[15:17] = [100, 200]
        rows[134] = 50
        weights = (100, 200, 1, 1, 1, 1, 1, 50)
        base = 0x100
        ram = bytearray(0x1000)
        core = SimpleNamespace(cpu=SimpleNamespace(mem_read=lambda a, n: ram[a:a+n]),
                               word=lambda a: struct.unpack_from(">I", ram, a)[0])
        struct.pack_into(">8I", ram, base + 0xAB8, *weights)
        struct.pack_into(">I", ram, base + 0xA78, sum(weights))
        self.assertEqual(check_cod(core, base, rows), weights)
        for off in (0xA78, 0xAB8, 0xAD4):
            ram[base + off] ^= 1
            with self.assertRaisesRegex(ValueError, "COD"):
                check_cod(core, base, rows)
            ram[base + off] ^= 1

    def test_beaune_cbe_accounting(self):
        from a7r2_beaune_avc import check_cbe
        parts = [struct.pack(">I", i) + bytes(i) for i in range(1, 9)]
        memory = bytearray(0x1000)
        core = SimpleNamespace(cpu=SimpleNamespace(mem_read=lambda a, n: memory[a:a+n]),
                               word=lambda a: struct.unpack_from(">I", memory, a)[0])
        for slot, sizes in ((0xB80, (5, 6, 7, 8)), (0xBDC, (9, 10, 11, 12))):
            struct.pack_into(">4I", memory, slot + 0x24, *(8*n for n in sizes))
            struct.pack_into(">I4xII", memory, slot + 0x4C, sum(sizes)-16, sum(sizes), sum(sizes))
        struct.pack_into(">4I", memory, 0xAD8, 26, 42, 26, 42)
        struct.pack_into(">I", memory, 0xA9C, 68)
        struct.pack_into(">I", memory, 0xAAC, 36)
        self.assertEqual(check_cbe(core, 0, parts), (26, 42))
        for off in (0xBA4, 0xBCC, 0xBD4, 0xBD8, 0xC34, 0xAD8, 0xAE4, 0xA9C, 0xAAC):
            memory[off] ^= 1
            with self.assertRaisesRegex(ValueError, "CBE"):
                check_cbe(core, 0, parts)
            memory[off] ^= 1
        probe = AvcProbe(None, None)
        with self.assertRaisesRegex(ValueError, "Out-of-order"):
            probe.count_part(core, 1, 0)
        with self.assertRaisesRegex(ValueError, "Incomplete"):
            probe.finish(core)

    def test_motion_cost_dispatch(self):
        from array import array
        from a7r2_beaune_video import BlockProbe, VideoInput, WIDTH
        video = VideoInput(None)
        self.assertIsNone(video.costs_for(2))
        video.motion_search = object()
        video.motion_by_slot = {6: (2, array("H", [7]) * BLOCKS),
                                7: (0, array("H", [53]) * BLOCKS)}
        probe = BlockProbe(video)
        probe.motion = video.costs_for(0)
        probe.measure(bytes([128]) * (WIDTH * 16), 0, 0)
        probe.results.clear()
        self.assertTrue(probe.ready(SimpleNamespace(local={0x476: 0}), 0x80018EA0, 0x407))
        self.assertEqual(probe.results, {0x410: 0, 0x413: 53})
        video.motion_by_slot[7] = (4, probe.motion)
        with self.assertRaisesRegex(ValueError, "VDI frame"):
            video.costs_for(0)

    def test_motion_trace(self):
        try:
            import cv2
            import numpy as np
        except ImportError:
            self.skipTest("optional OpenCV and NumPy")
        from a7r2_beaune_motion import MotionTrace
        raw = np.random.default_rng(7).integers(0, 256, (544, 960), dtype=np.uint8)
        moved = np.roll(raw, (4, -5), (0, 1))
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "trace.bin"
            with contextlib.closing(MotionTrace(path)) as trace:
                trace(tuple(range(15)), raw.tobytes(), moved.tobytes())
                black = bytes(544 * 960)
                costs = trace.search.costs(black, b"\xff" * len(black))
                self.assertEqual((costs.typecode, len(costs), min(costs), max(costs)),
                                 ("H", BLOCKS, 65280, 65280))
                moved[540:] ^= 0xFF
                self.assertFalse(trace.search.measure(np.roll(raw, (4, -5), (0, 1)).tobytes(),
                                                      moved.tobytes()).any())
                with self.assertRaises(ValueError):
                    trace.search.measure(b"", moved.tobytes())
            with self.assertRaises(FileExistsError):
                MotionTrace(path)
            data = path.read_bytes()
            self.assertEqual(struct.unpack_from("<4s6I", data), (b"MES1", 240, 135, 4, 0, 4, 6))
            field = np.frombuffer(data, dtype="<i2", offset=28).reshape(135, 240, 3)
            self.assertGreater(np.mean((field[8:-8, 8:-8] == [-5, 4, 0]).all(axis=2)), 0.95)
            self.assertTrue((field[:, :, 2] >= 0).all())

    @unittest.skipUnless(os.getenv("A7R2_BEAUNE") and os.getenv("A7R2_PREROLL"),
                         "requires private 36-picture PAL playback inputs")
    def test_esp_preroll(self):
        from a7r2_beaune_check import verify_frames
        from a7r2_beaune_player import VINFO, VIDEO, AUDIO
        root = Path(os.environ["A7R2_PREROLL"])
        files = {addr: (root / name).read_bytes() for addr, name in
                 ((VINFO, "indices.bin"), (VIDEO, "video.bin"), (AUDIO, "pcm.bin"))}
        commands = (root / "commands.bin").read_bytes()
        self.assertEqual(len(commands), 7 * 256)
        devices = []
        replay(Path(os.environ["A7R2_BEAUNE"]), 32, workers=True, on_ready=devices.append)
        c, = devices
        c.packets.clear()
        for i in range(0, len(commands), 256):
            c.command(commands[i:i + 256])
        self.assertEqual(c.packets.pop(), struct.pack("<3I", 0x03010000, 0, 0x23) + bytes(52))
        p = c.player
        self.addCleanup(p.close)
        p.pulse()
        self.assertEqual(c.packets.pop(), struct.pack("<3I", 0x03040000, 0, 1) + bytes(52))
        with contextlib.redirect_stdout(io.StringIO()):
            for _ in range(12000):
                packet = p.next_request(b"test")
                if packet is None:
                    break
                addr, n = struct.unpack_from("<II", packet, 8)
                base = next(a for a, b in files.items() if a <= addr and addr + n <= a + len(b))
                p.receive(packet[8:16] + files[base][addr - base:addr - base + n].ljust(248, b"\0"))
        self.assertEqual((p.transfers, p.units, p.video - VIDEO), (29, 37, 0x25F5BB))
        self.assertEqual(c.word(0x5C04C074), 0x148)
        self.assertEqual([struct.unpack_from("<I", b)[0] for b in c.packets], [0x09240000])
        c.packets.clear()
        self.assertEqual((p.reader.parsed, set(p.decode)), (2, {0, 1}))
        data = bytes(c.cpu.mem_read(0x37D0000, p.video - VIDEO))
        with contextlib.redirect_stdout(io.StringIO()):
            p.pulse()
        self.assertEqual(c.cpu.mem_read(0x37D0000, len(data)), data)
        self.assertEqual((p.pictures, p.reader.parsed, set(p.surfaces)), (6, 8, set(range(6))))
        self.assertEqual([(w.reader.parts, w.reader.sequences) for w in c.workers[:2]],
                         [(12, 7), (12, 7)])
        self.assertEqual([struct.unpack_from("<I", b)[0] for b in c.packets],
                         [0x06230000, 0x04320000, 0x04320000, 0x04210000])
        self.assertEqual([struct.unpack_from("<4I", b) for b in c.packets[1:3]],
                         [(0x04320000, 0, 38, 0x25F5BA), (0x04320000, 0, 0x1000018, 0x21BFF)])
        self.assertEqual(c.word(0x260F0C), 10)
        decoded = subprocess.check_output([
            "ffmpeg", "-nostdin", "-v", "error", "-xerror", "-err_detect", "explode",
            "-f", "h264", "-i", "-", "-pix_fmt", "nv12", "-f", "framemd5", "-"],
            input=data, timeout=45, text=False)
        hashes = [line.split(",")[-1].strip() for line in decoded.decode().splitlines()
                  if not line.startswith("#")]
        verify_frames(hashes, 36, True)
        import hashlib
        for slot, (key, position) in enumerate(sorted(p.frames.positions.items())[:6]):
            surface = p.surfaces[slot]
            y, uv = slot * 0x7F800, 0x400000 + slot * 0x3FC00
            order = (y, y + 0x3FC00, y + 0x800000, y + 0x83FC00,
                     uv, uv + 0x1FE00, uv + 0x17E800, uv + 0x19E600)
            pixels = b"".join(surface[addr] for addr in order)
            self.assertEqual(hashlib.md5(pixels).hexdigest(), hashes[position])
            self.assertEqual(pixels, p.frames.picture(*key))
        with self.assertRaisesRegex(ValueError, "Unmatched"):
            p.frames.picture(1, 1)
        snapshot = p.picture_info(b"test", c.packets[0])
        self.assertEqual(len(snapshot), 8 * 72)
        self.assertEqual(b"".join(snapshot[i + 8:i + 72] for i in range(0, len(snapshot), 72)),
                         c.cpu.mem_read(0x5F2E00, 512))
        self.assertTrue(all(snapshot[i:i + 8] == b"PINFtest" for i in range(0, len(snapshot), 72)))
        with self.assertRaisesRegex(ValueError, "window"):
            p.picture_info(b"test", bytes(64))
        c.packets.clear()

        # Isolated play-through. Issue the captured start and status
        # commands without a subsequent ARM stop. Validate every VDO
        # selection independently of the order submitted to the MBPs.
        display = []
        p.on_display = lambda pos, pixels: display.append((pos, hashlib.md5(pixels).hexdigest()))
        schedule = {3: (0x02060000, 0), 6: (0x022A0000, 68), 8: (0x032C0000, 70),
                    9: (0x02030000, 0), 42: (0x02030000, 0), 58: (0x02030000, 0)}
        replies = []
        with contextlib.redirect_stdout(io.StringIO()):
            for tick in range(110):
                if tick in schedule:
                    c.command(struct.pack("<II", *schedule[tick]).ljust(256, b"\0"))
                if tick:
                    p.pulse()
                for _ in range(2000):
                    packet = p.next_request(b"test")
                    if packet is None:
                        break
                    addr, n = struct.unpack_from("<II", packet, 8)
                    base = next(a for a, b in files.items() if a <= addr and addr + n <= a + len(b))
                    p.receive(packet[8:16] + files[base][addr - base:addr - base + n].ljust(248, b"\0"))
                replies.extend(struct.unpack_from("<I", b)[0] for b in c.packets)
                c.packets.clear()
                if 0x03220000 in replies:
                    break
        self.assertEqual((p.transfers, p.pictures, p.displayed), (55, 36, 36))
        self.assertEqual(display, list(enumerate(hashes)))
        self.assertEqual(replies[-1], 0x03220000)
        self.assertFalse(any(op >> 24 in (7, 8) for op in replies))
        self.assertEqual(c.cpu.mem_read(0x37D0000, len(data)), data)
        p.close()
        self.assertFalse(p.surfaces)
        self.assertIsNone(p.frames)

    def test_section_table(self):
        self.assertEqual(list(transfers(self.fixture())),
                         [(0, 0x07000000, 256), (256, 0, 8)])
        for invalid in [self.fixture(size=9), self.fixture(base=0x7ffffffc),
                        self.fixture(base=0x804ffffc), self.fixture(end=260),
                        self.fixture()[:-1], b"EndM"]:
            with self.assertRaises(ValueError):
                list(transfers(invalid))

    def test_reject_unknown_image(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            (path / "ipl.bin").write_bytes(bytes(18892))
            with self.assertRaisesRegex(ValueError, "4.01"):
                load_image(path, "ipl.bin")

    def test_boot_request_matches_both_images_and_handoff(self):
        frame = bytearray(HANDOFF + b"".join(bytes.fromhex(d) for _, d in IMAGES.values()))
        frame.extend(bytes(256 - len(frame)))
        check_boot(frame)
        for i in (0, 35, 36, 68, 99, 255):
            frame[i] ^= 1
            with self.assertRaises(ValueError):
                check_boot(frame)
            frame[i] ^= 1
        with self.assertRaises(ValueError):
            check_boot(frame[:-1])

    def test_picture_pacing_restores_only_running_guest(self):
        for running in (True, False):
            replies = [{"QMP": {}}, {"return": {}}, {"return": {"running": running}}]
            commands = ["qmp_capabilities", "query-status"]
            if running:
                replies.extend([{"event": "STOP"}, {"return": {}}, {"return": {}}])
                commands.extend(["stop", "cont"])
            with self.subTest(running=running), mock.patch("socket.socket") as factory:
                monitor = factory.return_value.__enter__.return_value
                monitor.makefile.return_value = io.BytesIO(
                    b"".join(json.dumps(item).encode() + b"\n" for item in replies))
                with self.assertRaisesRegex(ValueError, "picture failed"):
                    with pause_for_picture("pace.sock"):
                        raise ValueError("picture failed")
                self.assertEqual([json.loads(call.args[0])["execute"]
                                  for call in monitor.sendall.call_args_list], commands)

    @unittest.skipUnless(os.getenv("A7R2_MOVIE_CARD") and os.getenv("A7R2_MOVIE_ES"),
                         "requires a closed PAL card and its AVC export")
    def test_beaune_card_round_trip(self):
        from a7r2_beaune_check import check_clip, extract

        with tempfile.TemporaryDirectory() as directory:
            clip = Path(directory) / "C0001.MP4"
            extract(Path(os.environ["A7R2_MOVIE_CARD"]), clip)
            stream = Path(os.environ["A7R2_MOVIE_ES"])
            moving = os.getenv("A7R2_MOVING_BARS") == "1"
            result = check_clip(clip, stream, moving_bars=moving)
            if moving:
                self.assertEqual(result["matched_nv12_frames"], result["frames"])
                self.assertGreater(result["distinct_frames"], 1)
            self.assertGreater(result["frames"], 1)
            self.assertEqual(result["silent_stereo_pairs"], result["frames"] * 1920)
            damaged = Path(directory) / "truncated.h264"
            damaged.write_bytes(stream.read_bytes()[:-1])
            with self.assertRaisesRegex(ValueError, "slices"):
                check_clip(clip, damaged, moving_bars=moving)

    def test_new_export_after_controller_reload(self):
        # 4.01 can reload Beaune on the same socket between two Movie
        # presses. A boot without any pictures must not skip an ordinal.
        outputs = []
        counts = iter((24, 0, 36, 0))

        def boot(directory, strap, *, workers, handoff, on_ready):
            worker = SimpleNamespace(probe=SimpleNamespace(count=next(counts)))
            device = SimpleNamespace(workers=[worker], packets=[], clock_armed=lambda: False,
                                     dma_pending=lambda: False, take=1,
                                     set_scene=lambda scene, block, path, pcm: outputs.append(path))
            on_ready(device)
            return {}

        header = HANDOFF + b"".join(bytes.fromhex(d) for _, d in IMAGES.values())
        host, peer = socket.socketpair()
        with host, peer, contextlib.redirect_stdout(io.StringIO()), \
                mock.patch("a7r2_beaune_replay.replay", side_effect=boot):
            host.settimeout(4)
            peer.settimeout(4)
            for epoch in range(4):
                host.sendall(b"BOOT" + struct.pack("<I", epoch) + header.ljust(256, b"\0"))
            host.shutdown(socket.SHUT_WR)
            serve(peer, Path("."), scene=object(), avc_probe=Path("take.h264"))
        self.assertEqual(outputs, [Path(name) for name in (
            "take.h264", "take-0002.h264", "take-0002.h264", "take-0003.h264")])

    def test_bar_frames_in_presentation_order(self):
        from a7r2_beaune_check import verify_frames
        # Independent FFmpeg NV12 framemd5 output, excluding VDI padding.
        frames = ["477be7e88f5a72f8d48e3cdeedf59cc1", "40e2ec4d78e0f923a1e5a32e510c44a8",
                  "432914d0cb25b882f3bfe1b1e1b2f998"]
        verify_frames(frames, 3, True)
        for invalid in (frames[:1] * 3, frames[::-1], frames[1:], frames[2:] + frames[:2]):
            with self.assertRaises(ValueError):
                verify_frames(invalid, 3, True)
        with self.assertRaises(ValueError):
            verify_frames(frames, 3, False)

    def test_bar_slices_and_block_counts(self):
        from a7r2_beaune_bars import MovingBars, bars_picture
        with mock.patch("subprocess.run", side_effect=AssertionError("external encoder")):
            for kind, number, poc, idr in (("I", 0, 0, True), ("B", 1, -2, False),
                                          ("P", 1, 3, False), ("I", 4, 12, False)):
                scene = MovingBars().at(poc + 2)
                ram = scene.luma + scene.chroma
                pic = bars_picture(kind, number, poc, idr, ram, 0, Y_BYTES)
                self.assertEqual(len(pic.block_bits), BLOCKS)
                self.assertGreaterEqual(min(pic.block_bits), 0)
                self.assertEqual(len(pic.parts), 8)
                for start, end, part in zip(CUTS, CUTS[1:], pic.parts):
                    first, last = start * COLUMNS, end * COLUMNS
                    nal, = unpack_nals(part)
                    self.assertEqual(first_block(nal), first)
                    self.assertEqual(nal[0] & 31, 5 if idr else 1)
                    self.assertNotIn(b"\0\0\1", nal)
                    self.assertEqual(sum(pic.block_bits[first:last]), len(part) * 8)
                    self.assertGreater(pic.bits(first), 384 * 8)
                    self.assertLess(pic.bits(first + 1), 384 * 8)
            with self.assertRaisesRegex(ValueError, "Unsafe sample"):
                bars_picture("I", 0, 0, True, bytes(7680), 0, 3840)

    def test_link_rejects_invalid_frames(self):
        for data in [b"BOOT", b"BOOT" + bytes(260), b"SEND" + bytes(260)]:
            host, peer = socket.socketpair()
            with host, peer, self.assertRaises(ValueError):
                host.sendall(data)
                host.shutdown(socket.SHUT_WR)
                serve(peer, None)

    def test_vdi_pair_addressing(self):
        first = destinations(0, 0xB12580, 0x7476C0)
        self.assertEqual(first, (RAM_BASE, 0x6092C00, 0x7C76C00))
        for i in range(1, 5):
            small = 0x7476C0 + (i // 2) * 0xFF00 + (i % 2) * 0x800000
            self.assertEqual(destinations(0xFF000 * i, 0xB12580 + 0x7F800 * i, small),
                             tuple(a + i * step for a, step in
                                   zip(first, (Y_BYTES, Y_BYTES // 2, Y_BYTES // 16))))
        for args in ((-1, 1, 1), (0, 1, 0x7476C0), (0, 0xB12580, 0xFFFFFF),
                     (0, 0xB12580, 1 << 24), (0, 0xB12580, 0)):
            with self.assertRaises(ValueError):
                destinations(*args)
        with self.assertRaises(ValueError):
            Scene(b"", b"", b"")

    def test_avc_part_accounting(self):
        headers = [b"\x67\x80", b"\x68\x80"]
        slices = [b"\x65" + idr_header(i * 17 * COLUMNS, 0, 6, 3) + b"\x80" * (i + 32)
                  for i in range(8)]
        self.assertEqual(Picture.slices(START + START.join(headers + slices), 8, 17), slices)
        parts = []
        for i, nal in enumerate(slices):
            adapted = adapt_slice(nal, i * 17 * COLUMNS, CUTS[i] * COLUMNS)
            self.assertEqual(first_block(adapted), CUTS[i] * COLUMNS)
            parts.append(struct.pack(">I", len(adapted)) + adapted)
        picture = Picture(tuple(parts))
        for i, part in enumerate(picture.parts):
            span = range(CUTS[i] * COLUMNS, CUTS[i + 1] * COLUMNS)
            self.assertEqual(sum(map(picture.bits, span)), len(part) * 8)
        for invalid in ([], slices[:-1], slices[::-1], [b"\x65"] * 8, [b"\x61"] * 8):
            with self.assertRaises(ValueError):
                Picture.slices(START + START.join(headers + invalid), 8, 17)
        with self.assertRaises(ValueError):
            adapt_slice(slices[0], 1, 0)
        with self.assertRaises(ValueError):
            list(unpack_nals(parts[0][:-1]))

        probe = AvcProbe(None, None)
        probe.picture = picture
        probe.job = 0x35FB40
        probe.count_part(SimpleNamespace(word=lambda _: 77), 0, 0)
        self.assertEqual(probe.results[0x3DA], len(picture.parts[0]) * 8 - 80)
        with self.assertRaises(ValueError):
            probe.count_part(SimpleNamespace(word=lambda _: 77), 0, 0)
        self.assertFalse(probe.drained(None))
        self.assertFalse(probe.ready(None, 0x80018F98, 0x3D0))
        ram = bytearray(b"sentinel")
        core = SimpleNamespace(cpu=SimpleNamespace(beaune_ram=ram),
                               fifos=({0x601: 0x4C75800, 0x602: 0x204E00, 0x605: 1}, {}))
        with self.assertRaisesRegex(ValueError, "FIFO"):
            probe.store(core)
        self.assertEqual(ram, b"sentinel")

    @unittest.skipUnless(os.getenv("A7R2_BEAUNE"), "set A7R2_BEAUNE for the Unicorn replay")
    def test_link_holds_second_result_until_ack(self):
        tag = struct.pack("<I", 7)
        boot = HANDOFF + b"".join(bytes.fromhex(d) for _, d in IMAGES.values())
        cmd = struct.pack("<III", 0x03000000, 123, 0)
        host, peer = socket.socketpair()
        with host, peer, contextlib.redirect_stdout(io.StringIO()):
            host.settimeout(4)
            peer.settimeout(4)
            host.sendall(b"BOOT" + tag + boot.ljust(256, b"\0"))
            host.sendall(b"SEND" + tag + cmd.ljust(256, b"\0"))
            host.sendall(b"RACK" + tag + struct.pack("<I", 0x06000000) + bytes(252))
            host.shutdown(socket.SHUT_WR)
            serve(peer, Path(os.environ["A7R2_BEAUNE"]))
            peer.shutdown(socket.SHUT_WR)
            with host.makefile("rb") as stream:
                self.assertEqual(stream.read(72), b"FREE" + tag + struct.pack("<II", 16, 1) + bytes(56))
                version = stream.read(72)
                self.assertEqual(version[:12], b"RSLT" + tag + struct.pack("<I", 0x06000000))
                self.assertEqual(stream.read(72), b"FREE" + tag + bytes(64))
                packet = stream.read(72)
                self.assertEqual(packet[:8], b"RSLT" + tag)
                self.assertEqual(packet[24:36], cmd)
                self.assertEqual(stream.read(), b"")

    @unittest.skipUnless(os.getenv("A7R2_BEAUNE"), "set A7R2_BEAUNE for the Unicorn replay")
    def test_real_worker_startup_and_command_irq(self):
        devices = []
        result = replay(Path(os.environ["A7R2_BEAUNE"]), 32, workers=True, on_ready=devices.append)
        self.assertEqual(result["worker_words"], [(0x100, 0), (0x100, 0), (0x60c0, 0)])
        self.assertEqual(result["masks"], ["0x20000", "0x20000", "0x28000", "0x38000"])
        self.assertEqual(result["version"], "SW_VER_03_11_03")
        device, = devices
        self.assertEqual(len(device.packets), 1)
        self.assertEqual(device.packets.pop()[24:], bytes(40))
        device.parameters(struct.pack("<HH", 65532, 4) + b"test" + bytes(248))
        self.assertEqual(device.cpu.mem_read(PARAM_BASE + 65532, 4), b"test")
        with self.assertRaisesRegex(ValueError, "BAR4"):
            device.parameters(bytes(4))
        for offset, size in ((65535, 2), (0, 0), (0, 253)):
            with self.assertRaisesRegex(ValueError, "BAR4"):
                device.parameters(struct.pack("<HH", offset, size) + bytes(252))
        with self.assertRaisesRegex(ValueError, "BAR4"):
            device.parameters(struct.pack("<HH", 0, 8) + bytes(251) + b"!")
        for bad in (bytes(256), bytes(3) + b"\x41" + bytes(252), bytes(255)):
            with self.assertRaises(ValueError):
                device.command(bad)
        # An artificial, unsupported command. Check transport and the echo
        # inside the error reply, without counting this as a movie request.
        for seq in (1, 2):
            command = struct.pack("<III", 0x03000000, seq, 0)
            device.command(command.ljust(256, b"\0"))
            self.assertEqual(len(device.packets), 1)
            reply = device.packets.pop()
            self.assertEqual(struct.unpack_from("<I", reply)[0], 0x07050000)
            self.assertEqual(reply[16:28], command)
            self.assertEqual(reply[28:], bytes(36))

    @unittest.skipUnless(os.getenv("A7R2_BEAUNE"), "requires 4.01 controller and workers")
    def test_playback_vdo_start(self):
        devices = []
        replay(Path(os.environ["A7R2_BEAUNE"]), 32, workers=True, on_ready=devices.append)
        device, = devices
        device.packets.pop()
        # PAL 4K activation from the native player. No clip or firmware bytes.
        command = struct.pack("<15I", 0x0F010000, 0, 0x23030001, 0, 0x440200, 2, 0,
                              0x108080, 0x108080, 0x60100, 0x2580, 0, 0x30000, 0, 0)
        device.command(command.ljust(256, b"\0"))
        self.assertEqual(device.read(device.reg.UC_MIPS_REG_PC), HALT)
        self.assertEqual([device.word(0x5E000000 + i) for i in (0, 8, 16)],
                         [0x01000000, 0x02000000, 0x01000000])
        self.assertEqual([device.word(i) for i in (0x5C023C30, 0x5C023C6C, 0x5C02200C)],
                         [1, 1, 1])
        from a7r2_beaune_esp import EVENTS, MASK, POLL, STATUS, StreamProcessor
        self.assertEqual(device.esp.events, [(0x110, 0)])
        self.assertEqual(device.esp.cpu.reg_read(device.reg.UC_MIPS_REG_PC), POLL)
        self.assertEqual([device.word(i) for i in (PENDING, EVENTS, MASK, STATUS)], [0, 0, 1, 0])
        self.assertEqual(device.word(0x29CDE4), 0x1E04)
        self.assertEqual(device.word(0x29CDE8), 0x1E04)
        self.assertEqual(device.packets.pop(), struct.pack("<3I", 0x03010000, 0, 0x23) + bytes(52))
        # The player hands ESDMX a different pair of stream and info rings.
        descriptor = (0x10D72000, 32 << 20, 0x12D72000, 512 << 10,
                      0x03EDF630, 640, 0x03EE4650, 640)
        device.command(struct.pack("<10I", 0x0A300000, 0, *descriptor).ljust(256, b"\0"))
        self.assertEqual(device.read(device.reg.UC_MIPS_REG_PC), HALT)
        with self.assertRaisesRegex(ValueError, "already active"):
            device.esp.start()
        device.put(0x5C040010, 1)
        with self.assertRaisesRegex(ValueError, "program differs"):
            StreamProcessor(device)
        self.assertFalse(device.packets)

    def start_uhd(self, sync_offset=1800, setup=None, *, tick=4800, mbps=100):
        devices = []
        replay(Path(os.environ["A7R2_BEAUNE"]), 32, workers=True, on_ready=devices.append)
        device, = devices
        device.packets.pop()  # consume the boot version

        def send(payload):
            if setup is not None:
                setup.append(payload)
            device.command(payload)

        # Activation uses the whole picture period. The AVC timebase
        # uses two ticks per progressive picture.
        gop = 15 if tick == 4004 else 12
        hrd = mbps * 1_000_000 // 8192 - 1
        target = (mbps - 3) * 1_000_000 // 64 - 1
        # The fourth word varied between runs with different SYSV timing.
        command = struct.pack("<14I", 14 << 24, 0, 0x26030605, sync_offset,
                              (3840 << 16) | 2160, 0, 0, 0, 16, 0x01108080,
                              0, tick * 2 << 16 | 256, 0x03000000 | gop, 0)
        send(command.ljust(256, b"\0"))
        self.assertEqual(device.read(device.reg.UC_MIPS_REG_PC), HALT)
        self.assertEqual([w.requests for w in device.workers], [1, 0, 1])
        mbp, _, third = device.workers
        self.assertEqual(mbp.last_reply, bytes(8))
        self.assertEqual(third.last_reply, struct.pack(">II", 0x1070, 0x803610C0))
        for w in device.workers:
            self.assertEqual(w.read(w.reg.UC_MIPS_REG_PC), w.halt)
        for index, fifo in enumerate(mbp.fifos):
            self.assertEqual(fifo[0x500], 0x400000 + 0x800000 * index)
            self.assertEqual(fifo[0x50F], 1)
        self.assertEqual(device.capture_events, 1)
        for addr in (PENDING, PENDING_HI):
            self.assertEqual(device.word(addr), 0)
        for addr in (CAP_CLOCK, CAP_INPUT):
            self.assertEqual(device.word(addr + 4), 1)
        for i in range(4):
            self.assertEqual(device.word(0x5C01E01C + 0x80 * i), 1080 << 16)
        device.start_capture()
        self.assertEqual(device.capture_events, 1)
        self.assertFalse(device.video_armed())
        device.video_sync()
        self.assertEqual(device.packets, [struct.pack("<3I", 0x03010000, 0, 0x26) + bytes(52)])
        device.packets.clear()

        # Guest setup requests. Only the controller writes the stream
        # descriptor in its own memory, in big-endian order.
        video = 0x90E10000 - 0x80000000
        audio = 0x92E10000 - 0x80000000
        descriptor = (video, 32 << 20, audio, 512 << 10, 0x3EF96F0, 512, 0x3EF56D0, 512)
        commands = [
            (0x10550000, 0, 0x199, 0x140098, 0, 0, 0, 0x258, 0x13232,
             0xB71B00, 0x2E2D2800, 0xFCFC0000, 0x404, 0, 0, 0),
            (0x10560000, 0, 0, 0, 0, 0, 0, 0x2C2B2824, 0x0400F8F8,
             0x66663333, 0x33333333, 0x32321212, 0x08040004, 0xB71A, 0x10A, 0xD0005),
            (0x10570000, 0, 0x13880DAC, 0x23280000, 0x03E803E8, 0x0C0C0808,
             0x405C405C, 0x405C405C, 512, 0xFF000000, 0x7E650000, 0x9A8B0000, 0, 0, 0, 0),
            (0x10580000, 0, 0, 0, 0, 0, 0, 0xA05FA14F, 0xA010A0A2, 0xA05FA14F,
             0xA010A0A2, 0xC0C, 0x405C405C, 2, 0, 0),
            (0x10590000, 0, 0x1E0C0032, 0x03C003B6, 0x32000A, 0x14000B, *([0] * 10)),
            (0x0A300000, 0, *descriptor),
            (0x10110000, 0xFFFFFFFF, 0x6433EF86, 0xDD420104, 0x03000500,
             0x01010B01, tick, 240000, 0x03000000 | gop << 16 | gop * 2,
             0x07000003, 0x07000000 | hrd, target, 0x05031974, 0x170F0518, 0x2001B, 0),
        ]
        for words in commands:
            self.assertEqual(len(words), words[0] >> 24)
            send(struct.pack(f"<{len(words)}I", *words).ljust(256, b"\0"))
            self.assertEqual(device.packets, [])
        self.assertEqual(device.cpu.mem_read(0x50334C, 32), struct.pack(">8I", *descriptor))
        self.assertEqual(device.capture_events, 1)
        self.assertTrue(device.video_armed())
        send(struct.pack("<II", 0x02050000, 0) + bytes(248))
        self.assertEqual(device.packets.pop(), struct.pack("<3I", 0x03060000, 0, 0x7F0000) + bytes(52))
        send(struct.pack("<II", 0x02030000, 0) + bytes(248))
        self.assertEqual(device.packets, [])
        return device

    @unittest.skipUnless(os.getenv("A7R2_BEAUNE"), "set A7R2_BEAUNE for the Unicorn replay")
    def test_native_uhd_activation(self):
        device = self.start_uhd()
        for _ in range(17):  # exercise both sides of the 16-event path
            device.video_sync()
        self.assertEqual(device.packets, [struct.pack("<3I", 0x03040000, 0, 1) + bytes(52)])
        self.assertEqual(device.word(PENDING), 0)
        self.assertEqual(device.word(0x5C01E00C), 0)
        device.packets.clear()
        device.command(struct.pack("<II", 0x02050000, 0) + bytes(248))
        self.assertEqual(len(device.packets), 1)
        self.assertEqual(struct.unpack_from("<I", device.packets[0])[0], 0x03060000)

    @unittest.skipUnless(os.getenv("A7R2_BEAUNE") and os.getenv("A7R2_MBP_LOOP")
                         and shutil.which("ffmpeg"), "requires the native loop and 4.01")
    def test_two_moving_takes_and_pcm_wrap(self):
        self.replay_moving_takes((9, 78))

    @unittest.skipUnless(os.getenv("A7R2_BEAUNE") and os.getenv("A7R2_MBP_LOOP")
                         and shutil.which("ffmpeg"), "requires the native loop and 4.01")
    def test_five_takes_with_motion_costs(self):
        from a7r2_beaune_motion import MotionSearch
        try:
            search = MotionSearch()
        except ImportError:
            self.skipTest("optional OpenCV and NumPy")
        self.replay_moving_takes((9, 36, 12, 24, 78), search)

    @unittest.skipUnless(os.getenv("A7R2_BEAUNE") and os.getenv("A7R2_MBP_LOOP")
                         and shutil.which("ffmpeg"), "requires the native loop and 4.01")
    def test_fractional_uhd_profiles(self):
        from a7r2_beaune_bars import MovingBars
        from a7r2_beaune_check import verify_frames
        for tick, mbps in ((5005, 60), (4004, 100), (4800, 60)):
            with self.subTest(tick=tick), tempfile.TemporaryDirectory() as root:
                device = self.start_uhd(round(tick * 1.5), tick=tick, mbps=mbps)
                path = Path(root) / "inter.h264"
                device.set_scene(MovingBars(inter=True), avc_probe=path, pcm=True)
                video = device.workers[0].probe
                self.assertEqual(device.frame_tick, tick)
                self.assertEqual(video.gop, 15 if tick == 4004 else 12)
                device.video_sync()
                device.packets.clear()
                device.command(struct.pack("<II", 0x02050000, 0) + bytes(248))
                device.packets.clear()
                device.command(struct.pack("<10I", 0x0A100000, 13, 0x1FFFFFF, 0x7FFFF,
                                           0x1FF01FF, 0x632EA00, 90000, 90000, 99, 90000)
                               + bytes(216))
                for _ in range(55):
                    device.video_sync()
                    while device.dma_pending():
                        device.video_ack(device.pcm.expected_ack or video.expected_ack)
                    device.packets.clear()
                    if video.count >= 2 * video.gop + 3:
                        break
                self.assertGreaterEqual(video.count, 2 * video.gop + 3)
                self.assertGreater(video.skipped_blocks, 0)
                result = subprocess.run([
                    "ffmpeg", "-nostdin", "-loglevel", "info", "-xerror", "-i", str(path),
                    "-map", "0:v", "-c:v", "copy", "-bsf:v", "trace_headers",
                    "-frames:v", "1", "-f", "null", "-"], capture_output=True, check=True)
                for key, expected in (("num_units_in_tick", tick), ("time_scale", 240000),
                                      (r"bit_rate_value_minus1\[0\]", mbps * 1_000_000 // 8192 - 1)):
                    self.assertRegex(result.stderr.decode(), rf"{key}\s+[01]+ = {expected}\b")
                frames = subprocess.check_output([
                    "ffmpeg", "-nostdin", "-v", "error", "-xerror", "-err_detect", "explode",
                    "-i", str(path), "-fps_mode", "passthrough", "-pix_fmt", "nv12",
                    "-f", "framemd5", "-"])
                verify_frames([row.split()[-1].decode() for row in frames.splitlines()
                               if row.startswith(b"0,")], video.count, True, inter=True)

    def replay_moving_takes(self, lengths, search=None):
        from a7r2_beaune_bars import MovingBars
        from a7r2_beaune_check import verify_frames
        from a7r2_beaune_pcm import AUDIO_BUS, RING_BYTES

        setup = []
        device = self.start_uhd(sync_offset=7200, setup=setup)
        start = (0x0A100000, 13, 0x1FFFFFF, 0x7FFFF, 0x1FF01FF,
                 0x632EA00, 90000, 90000, 99, 90000)
        with tempfile.TemporaryDirectory() as directory:
            stream = Path(directory) / "motion.h264"
            device.set_scene(MovingBars(), avc_probe=stream, pcm=True)
            device.video.motion_search = search
            with self.assertRaisesRegex(ValueError, "still active"):
                device.next_take()
            for take, expected in enumerate(lengths, 1):
                stop = expected + 6
                if take > 1:
                    for message in setup:
                        device.command(message)
                        device.packets.clear()
                device.video_sync()
                device.packets.clear()
                device.command(struct.pack("<II", 0x02050000, 0) + bytes(248))
                device.packets.clear()
                device.command(struct.pack("<10I", *start) + bytes(216))
                video, pcm = device.workers[0].probe, device.pcm
                self.assertEqual(device.take, take)
                self.assertEqual(video.output, stream if take == 1 else
                                 stream.with_name(f"motion-{take:04d}.h264"))
                split = 0
                for tick in range(stop + 13):
                    # ARM consumed complete groups of 16 PCM records.
                    if tick in (40, 66):
                        n = 16 if tick == 40 else 32
                        device.command(struct.pack("<4I", 0x04310000, 0,
                                                   0x1100000 + n - 1, n * 5760 - 1) + bytes(240))
                    if tick == stop:
                        device.command(struct.pack("<3I", 0x03130000, tick + 6, 0x30000) + bytes(244))
                    device.video_sync()
                    while device.dma_pending():
                        if pcm.expected_ack and len(pcm.transfers) == 3:
                            split += 1
                            tail, head, index = pcm.transfers
                            self.assertEqual(tail, (AUDIO_BUS + RING_BYTES - 128, bytes(128)))
                            self.assertEqual(head, (AUDIO_BUS, bytes(5632)))
                            self.assertEqual(len(index[1]), 32)
                            with self.assertRaises(ValueError):
                                device.video_ack(bytes(8))
                        device.video_ack(pcm.expected_ack or video.expected_ack)
                    for packet in device.packets:
                        self.assertEqual(struct.unpack_from("<II", packet), (0x04310000, 0))
                    device.packets.clear()
                self.assertEqual(split, int(expected == 78))
                self.assertTrue(pcm.ended)
                self.assertEqual(video.count, expected)
                self.assertEqual(video.motion_pictures,
                                 expected - (expected + 11) // 12 if search else 0)
                device.command(struct.pack("<II", 0x02040000, 0) + bytes(248))
                self.assertEqual(device.packets.pop(), struct.pack("<II", 0x02020000, 0) + bytes(56))
                self.assertTrue(device.closed)
                frames = subprocess.check_output([
                    "ffmpeg", "-nostdin", "-v", "error", "-xerror", "-err_detect", "explode",
                    "-i", str(video.output), "-pix_fmt", "nv12", "-f", "framemd5", "-"])
                verify_frames([row.split()[-1].decode() for row in frames.splitlines()
                               if row.startswith(b"0,")], expected, True)

    @unittest.skipUnless(os.getenv("A7R2_BEAUNE") and shutil.which("ffmpeg") and
                         (os.getenv("A7R2_MBP_LOOP") or os.getenv("A7R2_LONG_AVC")),
                         "requires firmware and long AVC replay")
    def test_native_uhd_pcm_stop(self):
        from a7r2_beaune_pcm import AUDIO_BUS, INDEX_BUS

        # Use the activation and start pair from the PAL recording trace.
        # The earlier video-only fixture programs a different sync offset.
        device = self.start_uhd(sync_offset=7200)
        scene = Scene.load(Path(__file__).resolve().parents[1] / "docs/images/a7r2-raw-lake.png")
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "stream.h264"
            device.set_scene(scene, avc_probe=path, pcm=True)
            device.video_sync()
            device.packets.clear()
            device.command(struct.pack("<II", 0x02050000, 0) + bytes(248))
            device.packets.clear()
            start = (0x0A100000, 13, 0x1FFFFFF, 0x7FFFF, 0x1FF01FF,
                     0x632EA00, 90000, 90000, 99, 90000)
            device.command(struct.pack("<10I", *start) + bytes(216))
            pcm, video = device.pcm, device.workers[0].probe
            records = []
            for tick in range(23):
                if tick == 15:
                    device.command(struct.pack("<III", 0x03130000, 21, 0x30000) + bytes(244))
                device.video_sync()
                while device.dma_pending():
                    if pcm.expected_ack:
                        (bus, samples), (index, info) = pcm.transfers
                        self.assertEqual(bus, AUDIO_BUS + len(records) * 5760)
                        self.assertEqual(index, INDEX_BUS + len(records) * 32)
                        self.assertEqual(samples, bytes(5760))
                        length, flags, pts = struct.unpack_from(">3I", info)
                        self.assertEqual((length, pts), (5760, 90000 + 2700 * len(records)))
                        records.append(flags)
                        with self.assertRaisesRegex(ValueError, "audio DMA"):
                            device.video_ack(bytes(8))
                        device.video_ack(pcm.expected_ack)
                    else:
                        device.video_ack(video.expected_ack)
                for packet in device.packets:
                    self.assertEqual(struct.unpack_from("<II", packet), (0x04310000, 0))
                device.packets.clear()
            self.assertEqual(records, [0x01040000] * 12 + [0x01050000])
            self.assertTrue(pcm.ended)
            self.assertEqual(video.count, 9)
            self.assertEqual(device.word(PENDING), 0)
            self.assertEqual(device.word(0x5C018028), 0)
            device.command(struct.pack("<II", 0x02040000, 0) + bytes(248))
            self.assertEqual(device.packets, [struct.pack("<II", 0x02020000, 0) + bytes(56)])
            self.assertFalse(device.clock_armed())
            self.assertFalse(device.dma_pending())
            self.assertEqual(device.read(device.reg.UC_MIPS_REG_PC), HALT)

    @unittest.skipUnless(os.getenv("A7R2_BEAUNE") and shutil.which("ffmpeg"),
                         "requires 4.01 images and FFmpeg with libx264")
    def test_native_uhd_first_picture(self):
        device = self.start_uhd()
        scene = Scene.load(Path(__file__).resolve().parents[1] / "docs/images/a7r2-raw-lake.png")
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "sample.h264"
            device.set_scene(scene, avc_probe=path)
            device.video_sync()
            device.packets.clear()
            device.command(struct.pack("<II", 0x02050000, 0) + bytes(248))
            device.packets.clear()
            start = (0x0A100000, 12, 0x1FFFFFF, 0x7FFFF, 0x1FF01FF,
                     0x632EA00, 90000, 90000, 99, 90000)
            device.command(struct.pack("<10I", *start) + bytes(216))
            with contextlib.redirect_stdout(io.StringIO()):
                for _ in range(16):
                    device.video_sync()
            worker = device.workers[0]
            probe = worker.probe
            self.assertTrue(probe.finished)
            self.assertEqual((probe.analyzed, probe.consumed), (BLOCKS, BLOCKS))
            self.assertEqual(probe.replies, [struct.pack(">II", k, 0) for k in (0x20, 0x30, 0x40)])
            self.assertTrue(device.dma_pending())
            self.assertFalse(device.video_armed())
            self.assertIsNone(worker.waiting)
            self.assertEqual([f[0x601] for f in worker.fifos], [0x4C75800, 0x37C8000])
            self.assertFalse(device.packets)
            (bus, data), (info_bus, info) = probe.transfers
            self.assertEqual((bus, info_bus, len(info)), (0x50E10000, 0x43EF96F0, 64))
            self.assertEqual(len(data), sum(probe.lengths) + 217)
            units = list(unpack_nals(data))
            self.assertEqual([n[0] & 31 for n in units], [7, 8, 9, 6, 6, 6] + [5] * 8)
            self.assertEqual(path.read_bytes(), b"".join(START + n for n in units))
            # Even a one-byte change in the firmware destination must fail
            # validation before the peer publishes either transfer.
            device.cpu.mem_write(0x626900 + 20, struct.pack("<I", bus + 218))
            with self.assertRaisesRegex(ValueError, "Wrong AVC bank"):
                probe.collect(device)
            device.cpu.mem_write(0x626900 + 20, struct.pack("<I", bus + 217))
            blocks = list(transfer_frames(b"test", bus, data))
            for i, block in enumerate(blocks):
                self.assertEqual((len(block), block[:8]), (72, b"VDMAtest"))
                self.assertEqual(struct.unpack_from("<I", block, 8)[0], bus + 56 * i)
            self.assertEqual(b"".join(b[16:] for b in blocks)[:len(data)], data)
            decoded = subprocess.check_output([
                "ffmpeg", "-nostdin", "-v", "error", "-xerror", "-err_detect", "explode",
                "-i", str(path), "-pix_fmt", "nv12", "-f", "rawvideo", "pipe:1",
            ], timeout=30)
            size = 3840 * 2160
            self.assertEqual(len(decoded), size * 3 // 2)
            for expected, actual in ((scene.luma, decoded[:size]), (scene.chroma, decoded[size:])):
                errors = [abs(a - b) for a, b in zip(expected[::113], actual[::113])]
                self.assertLess(sum(errors) / len(errors), 3)
            first_ack = struct.pack("<II", bus + len(data), info_bus + len(info))
            self.assertEqual(first_ack, probe.expected_ack)
            with self.assertRaisesRegex(ValueError, "acknowledgement"):
                device.video_ack(first_ack[:-1] + b"\0")
            self.assertFalse(device.packets)
            original = device.word(0x6269C0 + 20)
            device.put(0x6269C0 + 20, 0)
            with self.assertRaisesRegex(ValueError, "fence"):
                device.video_ack(first_ack)
            device.put(0x6269C0 + 20, original)
            self.assertEqual(probe.count, 0)
            # The optional native callbacks keep the multi-frame replay
            # short. Run the pure Python version on explicit request.
            if not (os.getenv("A7R2_MBP_LOOP") or os.getenv("A7R2_LONG_AVC")):
                return
            for i in range(6):
                if not device.dma_pending():
                    for _ in range(4):
                        device.video_sync()
                        if device.dma_pending():
                            break
                self.assertTrue(device.dma_pending())
                self.assertEqual(probe.kind, "IBBPBB"[i])
                self.assertEqual(probe.poc, (0, -2, -1, 3, 1, 2)[i])
                self.assertEqual(probe.consumed, BLOCKS)
                self.assertEqual(probe.transfers[0][0], bus)
                self.assertEqual(probe.transfers[1][0], info_bus)
                bus += len(probe.transfers[0][1])
                info_bus += len(probe.transfers[1][1])
                device.video_ack(struct.pack("<II", bus, info_bus))
                self.assertEqual(probe.count, i + 1)
                self.assertEqual(device.word(PENDING), 0)
                self.assertEqual(device.word(0x5C018028), 0)
                self.assertEqual(struct.unpack_from("<4I", device.packets.pop(0)),
                                 (0x04310000, 0, (info_bus - 0x43EF96F0) // 32 - 1,
                                  bus - 0x50E10000 - 1))
                with self.assertRaises(ValueError):
                    device.video_ack(first_ack)
            self.assertFalse(device.dma_pending())
            hashes = subprocess.check_output([
                "ffmpeg", "-nostdin", "-v", "error", "-xerror", "-err_detect", "explode",
                "-i", str(path), "-f", "framemd5", "-"], timeout=30)
            frames = [line.split(b",")[-1] for line in hashes.splitlines() if not line.startswith(b"#")]
            self.assertEqual((len(frames), len(set(frames))), (6, 1))

    @unittest.skipUnless(os.getenv("A7R2_BEAUNE"), "set A7R2_BEAUNE for the Unicorn replay")
    def test_native_uhd_input_and_avc_wait(self):
        # Alternating black and white columns make the first DC costs
        # independent of Pillow and exercise the activity table bound.
        scene = Scene(b"\x10\xeb" * (Y_BYTES // 2), b"\x80" * (Y_BYTES // 2),
                      b"\x7e" * (Y_BYTES // 16))
        for probe in (False, True):
            with self.subTest(block_probe=probe):
                device = self.start_uhd()
                device.set_scene(scene, probe)
                device.video_sync()
                self.assertEqual(device.packets.pop()[:12], struct.pack("<3I", 0x03040000, 0, 1))
                device.command(struct.pack("<II", 0x02050000, 0) + bytes(248))
                self.assertEqual(device.packets.pop()[:4], struct.pack("<I", 0x03060000))
                start = (0x0A100000, 12, 0x1FFFFFF, 0x7FFFF, 0x1FF01FF,
                         0x632EA00, 90000, 90000, 99, 90000)
                device.command(struct.pack("<10I", *start) + bytes(216))
                # A parameter for frame 14 must arrive at least two input
                # events in advance. Keep both the timely and late paths.
                for _ in range(11 if probe else 12):
                    device.video_sync()
                param = (0x07150000, 14, 0x160100, 0, 0, 0, PARAM_BASE)
                device.command(struct.pack("<7I", *param) + bytes(228))
                if not probe:
                    self.assertEqual(device.packets.pop()[:12],
                                     struct.pack("<III", 0x0B050000, 13, 0x13))
                self.assertFalse(device.packets)
                device.command(struct.pack("<II", 0x02050000, 0) + bytes(248))
                # With the timely request the next query returns the
                # second 1 KiB slot. A rejected request leaves slot 0 free.
                offset = PARAM_BASE + (1024 if probe else 0)
                self.assertEqual(device.packets.pop()[:12],
                                 struct.pack("<III", 0x03060000, 0, offset))
                with contextlib.redirect_stdout(io.StringIO()):
                    for _ in range(20):
                        device.video_sync()
                video = device.video
                self.assertEqual((video.frames, video.comparisons), (3, 3))
                self.assertFalse(video.motion_queue)
                self.assertEqual(video.last_planes, (0x17F0000, 0x688AC00, 0x7D75C00))
                for addr, plane in zip(video.last_planes, (scene.luma, scene.chroma, scene.reduced)):
                    self.assertEqual(device.cpu.beaune_ram[addr:addr + len(plane)], plane)
                mbp = device.workers[0]
                self.assertEqual(mbp.last_request, struct.pack(">II", 0x20, 0x8035FB40))
                self.assertEqual((mbp.local[0x910], mbp.local[0x912]), (0x1FE000, 0xC11580))
                self.assertEqual(mbp.waiting, 0x3D0 if probe else 0x901)
                pc = mbp.read(mbp.reg.UC_MIPS_REG_PC)
                self.assertEqual(pc, 0x80018F98 if probe else 0x80018CB8)
                self.assertEqual(mbp.word(pc & 0x1FFFFFFF), 0x68006000 | mbp.waiting)
                if probe:
                    self.assertEqual(mbp.probe.samples, [(126, 110, 28032)] * 4)
                    self.assertFalse(mbp.probe.results)
                self.assertIsNone(mbp.last_reply)
                self.assertFalse(device.video_armed())
                self.assertTrue(device.clock_armed())
                self.assertEqual(device.packets, [])
                self.assertEqual(device.word(PENDING), 0)
                self.assertEqual(device.word(PENDING_HI), 0)
                # The timer still renews mailbox credits with MBP0 blocked.
                for _ in range(12):
                    device.video_sync()
                    device.command(struct.pack("<II", 0x02050000, 0) + bytes(248))
                    self.assertEqual(device.packets.pop()[:4], struct.pack("<I", 0x03060000))
                self.assertEqual(mbp.read(mbp.reg.UC_MIPS_REG_PC), pc)
                self.assertEqual(video.frames, 3)

    @unittest.skipUnless(os.getenv("A7R2_BEAUNE"), "set A7R2_BEAUNE for the Unicorn replay")
    def test_native_uhd_input_divider(self):
        device = self.start_uhd()
        device.input_divider = 2
        device.video_sync()
        self.assertEqual(device.packets.pop()[:12], struct.pack("<3I", 0x03040000, 0, 1))
        device.command(struct.pack("<II", 0x02030000, 0) + bytes(248))
        device.video_sync()
        self.assertFalse(device.packets)
        device.video_sync()
        self.assertEqual(device.packets.pop()[:12], struct.pack("<3I", 0x03040000, 0, 2))

    @unittest.skipUnless(os.getenv("A7R2_BEAUNE"), "set A7R2_BEAUNE for the Unicorn replay")
    def test_replay(self):
        for strap, outcome in [(0, "diagnostic mailbox write"), (32, "scheduler idle path")]:
            with self.subTest(strap=strap):
                result = replay(Path(os.environ["A7R2_BEAUNE"]), strap)
                self.assertEqual(result["outcome"], outcome)
                self.assertEqual(result["dma_transfers"], 10)
                self.assertEqual(result["verified_segments"], 9)
                self.assertEqual(result["stages"][-6:], ["0x55", "0x30", "0x31", "0x32", "0x33", "0x0"])


if __name__ == "__main__":
    unittest.main()

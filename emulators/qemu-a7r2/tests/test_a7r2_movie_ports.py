# SPDX-License-Identifier: GPL-2.0-or-later
"""Movie-port tests with generated inputs and no camera firmware."""

from io import BytesIO
from pathlib import Path
from types import SimpleNamespace
import struct
import sys
import tempfile
import unittest
from unittest.mock import patch
import wave
import zlib

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from a7r2_beaune_bars import MovingBars, bars_picture
from a7r2_beaune_decode import Pictures, PREFIX
from a7r2_beaune_link import frame_ms, scene_packets
from a7r2_beaune_pcm import FRAME_BYTES, swap_samples, wave_source, wave_sink
from a7r2_beaune_player import AUDIO, CAPACITIES, DMA, ESP_DMA, LOOKAHEAD, Player, RINGS, Read
from a7r2_beaune_video import Y_BYTES


class MoviePorts(unittest.TestCase):
    def test_trick_play_restarts_at_ring_origin(self):
        p = Player.__new__(Player)
        p.active = True
        p.trick = p.awaiting_start = False
        p.clip_ended = False
        p.ends = [a + 640 for a in RINGS]
        p.taken = [a + 512 for a in RINGS]
        p.frames = p.read = None
        p.decode = {}
        p.command(struct.pack("<4I", 0x032B0000, 31, 0, 0))
        self.assertTrue(p.stopping)
        self.assertEqual(p.stop_at, 33)
        p.command(struct.pack("<4I", 0x0A210000, 0xFFFFFFFF, 0x01010000, 0))
        self.assertEqual(p.ends, list(RINGS))
        self.assertIsNone(p.stop_at)
        self.assertEqual(p.taken, list(RINGS))
        self.assertFalse(p.running())
        p.command(struct.pack("<4I", 0x04320000, 0xFFFFFFFF, 0x00070006, 0x2B65B))
        self.assertTrue(p.running())
        self.assertEqual(p.ends[0] - p.video, 3 * (412 + 58840))
        self.assertEqual(p.ends[2] - RINGS[2], 7 * 32)
        p.result(struct.pack("<2I", 0x04210000, 42))
        self.assertTrue(p.awaiting_start)
        p.command(struct.pack("<4I", 0x022A0000, 48, 0, 0))
        self.assertFalse(p.awaiting_start)
        p.result(struct.pack("<2I", 0x03220000, 0))
        p.command(struct.pack("<4I", 0x032B0000, 64, 0, 0))
        self.assertFalse(p.awaiting_start)
        self.assertIsNone(p.stop_at)

    def test_trick_stop_waits_for_firmware_countdown(self):
        from a7r2_beaune_player import STOP_COUNT, STOP_PENDING, STOP_STATE
        p = Player.__new__(Player)
        p.active = p.trick = True
        p.ends = [a + 128 for a in RINGS]
        p.read = None
        p.decode = {}
        p.units, p.pictures, p.last_display = 6, 3, 2
        regs = {STOP_STATE: 14, STOP_PENDING: 1, STOP_COUNT: 5}
        p.c = SimpleNamespace(word=lambda a: regs.get(a, 0), packets=[])
        edges = []

        def clock():
            edges.append(regs[STOP_COUNT])
            regs[STOP_COUNT] -= 1
            if not regs[STOP_COUNT]:
                regs.update({STOP_STATE: 3, STOP_PENDING: 0})

        p.pulse = clock
        p.command(struct.pack("<4I", 0x032B0000, 76, 1, 0))
        for address, value in ((STOP_COUNT, 9), (STOP_STATE, 3), (STOP_PENDING, 0),
                               (DMA + 0x44, 1), (0x10000030, 4)):
            old = regs.get(address, 0)
            regs[address] = value
            p.drain_trick_stop()
            regs[address] = old
        p.c.packets.append(b"pending")
        p.drain_trick_stop()
        p.c.packets.clear()
        p.last_display = 1
        p.drain_trick_stop()
        self.assertFalse(edges)
        p.last_display = 2
        p.drain_trick_stop()
        p.drain_trick_stop()
        self.assertEqual(edges, [5, 4, 3, 2, 1])

        # A stalled counter cannot cause an unbounded wait or a fake ACK.
        regs.update({STOP_STATE: 14, STOP_PENDING: 1, STOP_COUNT: 4})
        p.pulse = lambda: edges.append(regs[STOP_COUNT])
        p.drain_trick_stop()
        self.assertEqual(edges[5:], [4])
        self.assertEqual(p.c.packets, [])

    def test_trick_play_groups_own_their_parameters(self):
        frames = Pictures()
        headers = PREFIX + b"\x67sps" + PREFIX + b"\x68pps"
        idr = PREFIX + b"\x09\x10" + PREFIX + b"\x65frame"
        for i in range(3):
            frames.append(headers)
            frames.append(idr)
        self.assertEqual([(pos, bytes(data), count) for pos, data, count in frames.groups],
                         [(i * len(headers + idr), headers + idr, 1) for i in range(3)])

    def test_inbox_backpressure(self):
        from a7r2_beaune_link import Controller, INBOX, PENDING, TIMER
        for reopen, expected in ((0, 0), (9, 9), (40, 40), (41, None)):
            with self.subTest(reopen=reopen):
                c = Controller.__new__(Controller)
                c.video = None
                regs = {INBOX + 8: 1 << 24, INBOX + 0x2C: 4 << 24,
                        TIMER: 27000, TIMER + 8: 0xE2}
                c.word = lambda a: regs.get(a, 0)
                c.put = regs.__setitem__
                c.player = SimpleNamespace(elapsed_ticks=0, running=lambda: True)
                c.acks = []
                frees, ticks = [], []
                c.on_consumed = lambda: frees.append(len(ticks))

                def tick(bit, *, dispatch):
                    self.assertEqual((bit, dispatch, regs[PENDING]), (1, False, 4))
                    self.assertEqual(frees, [])
                    ticks.append(bit)
                    if len(ticks) == reopen:
                        regs[INBOX + 0x20] = 4 << 24

                def enter(pending, mask):
                    self.assertEqual((pending, mask), (4, 0x400))
                    if len(ticks) == reopen:
                        c.strobe(None, None, INBOX + 12, 4, 1 << 24, None)

                c.high_irq = tick
                c._enter_irq = enter
                if expected is None:
                    with self.assertRaisesRegex(ValueError, "acknowledgement"):
                        c.interrupt(4, 0x400, INBOX + 12)
                    self.assertEqual((len(ticks), frees, regs[PENDING]), (40, [], 4))
                else:
                    c.interrupt(4, 0x400, INBOX + 12)
                    self.assertEqual((c.player.elapsed_ticks, frees, regs[PENDING]),
                                     (expected, [expected], 0))

    def test_esp_wrap_respects_firmware_mask(self):
        from a7r2_beaune_esp import StreamProcessor
        esp = StreamProcessor.__new__(StreamProcessor)
        esp.controller = SimpleNamespace(word=lambda _: 0x80000052,
                                         reg=SimpleNamespace(UC_MIPS_REG_PC=0))
        esp.events = []
        for pc, value in ((0xB58, 5), (0x1020, 5), (0xDEC, 7)):
            esp.signal(SimpleNamespace(reg_read=lambda _: pc), None, 0, 4, value, None)
            self.assertFalse(esp.events)
        for pc, value in ((0x8D4, 4), (0xCDC, 6), (0x148, 1), (0x100, 5)):
            esp.signal(SimpleNamespace(reg_read=lambda _: pc), None, 0, 4, value, None)
            self.assertEqual(esp.events.pop(), (pc, value))
        esp.controller.word = lambda _: 0x80000072
        esp.signal(SimpleNamespace(reg_read=lambda _: 0xB58), None, 0, 4, 5, None)
        self.assertEqual(esp.events, [(0xB58, 5)])

    def test_third_audio_index_list_and_fences(self):
        from a7r2_beaune_avc import FENCES
        base = 0x5F7240
        ram = bytearray(base + 256)
        for i, fence in enumerate(FENCES):
            link = base + 64 * i
            struct.pack_into("<13I", ram, link, 0x1FC06380, 0, 0x730, 0, 0, fence,
                             0, 0x731, 0, 0, 1, 4, link + 64 if i < 3 else 0)
        src = RINGS[3] + 0x820
        descriptor = struct.pack(">16I", src, 0, 0x731, 1, 0, 0x5F8D20, 0, 0x731,
                                 0, 0, 1, 0x160, base, 0, 0, 0)
        p = Player.__new__(Player)
        p.c = SimpleNamespace(cpu=SimpleNamespace(beaune_ram=ram, mem_read=lambda *_: descriptor))
        p.taken = [*RINGS[:3], src]
        p.ends = [*RINGS[:3], src + 0x160]
        request = p.descriptor()
        self.assertEqual((request.address, request.length), (src, 0x160))
        ram[base + 20] ^= 1
        with self.assertRaisesRegex(ValueError, "fence"):
            p.descriptor()

    def test_esp_backpressure_allows_pcm(self):
        p = Player.__new__(Player)
        status = {ESP_DMA + 0x44: 1}
        p.c = SimpleNamespace(word=lambda a: status.get(a, 0))
        p.stopping = False
        p.decode = {}
        p.pictures = 0
        p.units = 36
        self.assertTrue(p.esp_ready())
        p.units += 1
        self.assertFalse(p.esp_ready())
        p.stopping = True
        self.assertTrue(p.esp_ready())
        p.decode[0] = object()
        self.assertFalse(p.esp_ready())
        p.stopping = False
        p.pictures = 23
        p.units = 1 + p.pictures + LOOKAHEAD
        self.assertFalse(p.dma_ready())
        status[DMA + 0x44] = 1
        self.assertTrue(p.dma_ready())
        status.clear()
        status[ESP_DMA + 0x44] = 1
        p.pictures += 1
        self.assertTrue(p.dma_ready())

    def test_journal_round_trip_and_mismatch(self):
        from a7r2_beaune_journal import Journal
        frame = b"RACK" + bytes(260)
        response = b"RSLT" + bytes(68)
        sink = BytesIO()
        trace = BytesIO()
        socket = SimpleNamespace(makefile=lambda _: BytesIO(frame), sendall=sink.write)
        with Journal(trace, socket).makefile("rb") as link:
            link.sendall(response)
            self.assertEqual(link.read(264), frame)
            link.sendall(b"PGET" + bytes(64))
            self.assertFalse(link.read(264))
        self.assertEqual(sink.getvalue(), response + b"PGET" + bytes(64))
        trace.seek(0)
        with Journal(trace).makefile("rb") as link:
            link.sendall(response)
            self.assertEqual(link.read(264), frame)
            link.sendall(b"PGET" + bytes(64))
            self.assertFalse(link.read(264))
        trace.seek(0)
        with self.assertRaisesRegex(ValueError, "mismatch"), Journal(trace).makefile("rb") as link:
            link.sendall(response[:-1] + b"1")

    def test_vdi_reorder_requires_actual_captures(self):
        from a7r2_beaune_inter import InterEncoder, Sequence, header
        from a7r2_beaune_avc import CUTS, first_block
        with tempfile.TemporaryDirectory() as root:
            with self.assertRaisesRegex(ValueError, "two scene images"):
                Sequence(Path(root))
        encoder = InterEncoder(12)
        scenes = [object() for _ in range(3)]
        video = SimpleNamespace(captured={2: (2, scenes[2])})
        with self.assertRaisesRegex(ValueError, "Missing reordered"):
            encoder.picture(video, 2, scenes[2], "I", 0, 0, True)
        video.captured.update({i: (i, s) for i, s in enumerate(scenes)})

        def strips(group, top, bottom, keyint):
            self.assertEqual(group, [scenes[2], *scenes])
            self.assertEqual(keyint, 3)
            return [[header(i * 4080, k, n, p, False, sony=False) + b"payload"
                     for i in range(7 if top else 1)]
                    for k, n, p in (("I", 0, 0), ("I", 1, 6), ("B", 2, 2), ("B", 2, 4))]

        with patch("a7r2_beaune_inter.encode_strip", strips):
            for index, kind, number, poc in ((2, "I", 0, 0), (0, "B", 1, -2), (1, "B", 1, -1)):
                picture = encoder.picture(video, index, scenes[index], kind, number, poc, not number)
                self.assertEqual([first_block(part[4:]) for part in picture.parts],
                                 [row * 240 for row in CUTS[:-1]])
                self.assertEqual(sum(picture.bits(i) for i in range(32400)),
                                 8 * sum(map(len, picture.parts)))
        self.assertFalse(encoder.pending)

    def test_port_order_padding_and_repeat(self):
        with tempfile.TemporaryDirectory() as root:
            path = Path(root) / "port.wav"
            samples = struct.pack(">hh", -48, 1024) * 1441
            with wave_sink(path) as out:
                out(samples)
            with wave.open(str(path), "rb") as src:
                self.assertEqual(src.readframes(1), struct.pack("<hh", -48, 1024))
            with wave_source(path) as read:
                self.assertEqual(read(0), samples[:FRAME_BYTES])
                self.assertEqual(read(1), samples[-4:] + bytes(FRAME_BYTES - 4))
                self.assertEqual(read(2), bytes(FRAME_BYTES))
                self.assertEqual(read(0), samples[:FRAME_BYTES])
            with self.assertRaises(FileExistsError), wave_sink(path):
                pass
            with self.assertRaises(ValueError):
                swap_samples(samples[:-2])
            with wave.open(str(path), "wb") as src:
                src.setparams((1, 2, 48000, 0, "NONE", ""))
            with self.assertRaisesRegex(ValueError, "stereo"), wave_source(path):
                pass

    def test_shared_preview(self):
        scene = MovingBars(inter=True).at(17)
        packets = b"".join(scene_packets(b"TEST", scene))
        self.assertEqual(packets[:8], b"SCN1TEST")
        n, size = struct.unpack_from("<II", packets, 8)
        self.assertEqual(size, 640 * 360 * 3 // 2)
        self.assertEqual(len(packets), 72 * (1 + (n + 63) // 64))
        data = bytearray()
        for i in range(72, len(packets), 72):
            self.assertEqual(packets[i:i + 8], b"SDATTEST")
            data.extend(packets[i + 8:i + 72])
        self.assertFalse(any(data[n:]))
        nv12 = zlib.decompress(data[:n])
        self.assertEqual(len(nv12), size)
        self.assertEqual(nv12[:640], scene.luma[:3840:6])
        self.assertEqual(nv12[640*360:640*361:2], scene.chroma[:3840:12])
        self.assertEqual(nv12[640*360+1:640*361:2], scene.chroma[1:3840:12])
        with self.assertRaises(ValueError):
            next(scene_packets(b"X", scene))

    def test_skip_unchanged_columns(self):
        bars = MovingBars(inter=True)
        first, nxt = bars.at(2), bars.at(5)
        for plane in ("luma", "chroma"):
            a, b = getattr(first, plane), getattr(nxt, plane)
            self.assertEqual(a[:960], b[:960])
            self.assertEqual(a[2880:3840], b[2880:3840])
            self.assertNotEqual(a[960:2880], b[960:2880])
        ram = nxt.luma + nxt.chroma
        args = (1, 3, False, ram, 0, Y_BYTES)
        plain = bars_picture("P", *args)
        mixed = bars_picture("P", *args, 0xF00F)
        self.assertLess(sum(mixed.block_bits), sum(plain.block_bits))
        self.assertEqual(sum(mixed.block_bits), 8 * sum(map(len, mixed.parts)))
        self.assertEqual(len(mixed.block_bits), 32400)
        with self.assertRaises(ValueError):
            bars_picture("B", *args, 0xF00F)

    def test_clock_carry(self):
        for tick, frames in [(4004, 30000), (5005, 24000), (4800, 25025)]:
            self.assertEqual(sum(frame_ms(i, tick) for i in range(frames)), 1_001_000)

    def test_read_across_publication_boundary(self):
        completed = []
        cap = CAPACITIES[1]
        read = Read(AUDIO + cap - 8, 48, completed.append, (AUDIO, cap))
        for addr, n in ((AUDIO + cap - 8, 8), (AUDIO, 40)):
            request = read.request(b"test")
            self.assertEqual(request[8:16], struct.pack("<II", addr, n))
            self.assertFalse(completed)
            read.receive(request[8:16] + bytes([n]) * n + bytes(248 - n))
        self.assertEqual(completed, [bytes([8]) * 8 + bytes([40]) * 40])

    def test_batched_dma_is_ordered(self):
        done = []
        read = Read(AUDIO + 504, 310, done.append, (AUDIO, 512))
        packets = read.request(b"test", batch=16)
        headers = [packets[i + 8:i + 16] for i in range(0, len(packets), 72)]
        self.assertEqual([struct.unpack("<II", b) for b in headers],
                         [(AUDIO + 504, 8), (AUDIO, 248), (AUDIO + 248, 54)])
        with self.assertRaises(ValueError):
            read.receive(headers[1] + bytes(248))
        for h in headers:
            self.assertFalse(done)
            read.receive(h + bytes(248))
        self.assertEqual(done, [bytes(310)])

    def test_ring_overrun(self):
        p = Player.__new__(Player)
        p.active = True
        p.taken = list(RINGS)
        p.ends = list(RINGS)

        def publish(index, end):
            p.command(struct.pack("<4I", 0x04320000, 0, (1 << 24) | index, end - 1))

        publish(0, CAPACITIES[1] - 8)
        with self.assertRaisesRegex(ValueError, "overran"):
            publish(1, 16)
        p.taken[1] += 16
        publish(1, 16)
        self.assertEqual(p.ends[1], AUDIO + CAPACITIES[1] + 16)

    def test_idr_lookahead_is_bounded(self):
        headers = PREFIX + b"\x67setup" + PREFIX + b"\x68pps"
        frame = PREFIX + b"\x09\x10" + PREFIX + b"\x65frame"

        class Window:
            alive = 0

            def __init__(self, data):
                assert data == headers + frame
                self.positions = {(0, len(data)): 0}
                Window.alive += 1

            def picture(self, pos, size):
                return pos, size

            def close(self):
                Window.alive -= 1

        with patch("a7r2_beaune_decode._Window", Window):
            frames = Pictures()
            frames.append(headers)
            for i in range(180):
                start = frames.offset if i else 0
                frames.append(frame)
                key = start, frames.offset - start
                self.assertEqual(frames.picture(*key), (0, len(headers + frame)))
                self.assertEqual(frames.positions, {key: i})
                self.assertEqual(len(frames.groups), 1)
                self.assertEqual(Window.alive, 1)
            with self.assertRaises(ValueError):
                frames.picture(0, len(headers + frame))
            frames.close()
            self.assertEqual(Window.alive, 0)

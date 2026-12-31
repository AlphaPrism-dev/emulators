#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Movie interface, clock, media integrity and device tests without firmware."""
from argparse import Namespace
from contextlib import redirect_stdout
from fractions import Fraction
import io
import json
from pathlib import Path
import shutil
import socket
import subprocess
import sys
import tempfile
import time
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from a7r2_movie_card import CLUSTER, publish, extract
from a7r2_sd_bench import QEMU, benchmark

try:
    from PIL import Image
except ImportError:
    Image = None
else:
    from a7r2_movie import Session, due, NS
    from a7r2_codec import Sensor, Mode


class Scratch(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory(dir="/tmp")
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)


class Card(Scratch):
    def test_roundtrip(self):
        for n in (1, CLUSTER, CLUSTER + 43):
            clip = self.root / str(n)
            image = clip.with_suffix(".img")
            copy = clip.with_suffix(".mp4")
            clip.write_bytes(bytes(range(251)) * (n // 251) + bytes(n % 251))
            info = publish(clip, image)
            self.assertEqual(extract(image, copy), info["sha256"])
            self.assertEqual(copy.read_bytes(), clip.read_bytes())
            with self.assertRaises(FileExistsError):
                publish(clip, image)
            with self.assertRaises(FileExistsError):
                extract(image, copy)

    def test_clip_number(self):
        clip, card, out = (self.root / name for name in ("clip", "card", "copy"))
        clip.write_bytes(b"second take")
        publish(clip, card)
        for number in (0, 2, 10000):
            with self.assertRaises(ValueError):
                extract(card, out, clip_number=number)
            self.assertFalse(out.exists())
        # Rename the one fixture entry in the CLIP directory.
        with card.open("r+b") as disk:
            disk.seek(4194304 + 14)
            reserved = int.from_bytes(disk.read(2), "little")
            disk.seek(4194304 + 36)
            fat = int.from_bytes(disk.read(4), "little")
            offset = 4194304 + 512 * (reserved + 2 * fat) + 3 * CLUSTER + 64
            disk.seek(offset)
            self.assertEqual(disk.read(11), b"C0001   MP4")
            disk.seek(offset)
            disk.write(b"C0002   MP4")
        extract(card, out, clip_number=2)
        self.assertEqual(out.read_bytes(), clip.read_bytes())

    def test_bad_fat(self):
        clip, card = self.root / "clip", self.root / "card"
        clip.write_bytes(bytes(CLUSTER + 1))
        publish(clip, card)
        with card.open("r+b") as f:
            f.seek(4194304 + 14)
            base = 4194304 + int.from_bytes(f.read(2), "little") * 512
            f.seek(4194304 + 36)
            size = int.from_bytes(f.read(4), "little") * 512
            for offset in (base, base + size):
                f.seek(offset + 6 * 4)
                f.write((6).to_bytes(4, "little"))
                f.flush()
                with self.assertRaisesRegex(ValueError, "copies" if offset == base else "chain"):
                    extract(card, self.root / str(offset))

    def test_empty(self):
        clip = self.root / "empty"
        clip.touch()
        with self.assertRaises(ValueError):
            publish(clip, self.root / "card")
        self.assertFalse((self.root / "card").exists())

    def test_sdhci(self):
        plain = benchmark(128, 1, False)
        uhs = benchmark(128, 1, True)
        self.assertEqual(plain["sha256"], uhs["sha256"])


@unittest.skipUnless(Image, "Pillow required")
class Movie(Scratch):
    def test_clock(self):
        fps = Fraction(30000, 1001)
        self.assertEqual(due(1001 * NS, fps), 30000)
        self.assertEqual(due(1001 * NS - 1, fps), 29999)
        self.assertEqual(due(40_000_000, Fraction(25)), 1)

    def test_crops(self):
        path = self.root / "scene.png"
        im = Image.new("RGB", (192, 108), "blue")
        im.paste("red", (0, 0, 20, 108))
        im.save(path)
        mode = Mode(192, 108, Fraction(25), 50)
        self.assertEqual(Sensor(path, mode, "full", False).frame(0).getpixel((0, 0)),
                         (255, 0, 0))
        self.assertEqual(Sensor(path, mode, "s35", False).frame(0).getpixel((0, 0)),
                         (0, 0, 255))
        moving = Sensor(path, mode, "full", True)
        self.assertNotEqual(moving.frame(0).tobytes(), moving.frame(50).tobytes())

    @unittest.skipUnless(shutil.which("ffmpeg") and shutil.which("ffprobe"), "requires FFmpeg")
    def test_controls_and_card_playback(self):
        # Some FFmpeg builds do not support PCM in an MP4 container.
        probe = subprocess.run(["ffmpeg", "-v", "error", "-nostdin", "-f", "lavfi",
                                "-i", "anullsrc=r=48000:cl=stereo", "-t", "0.05",
                                "-c:a", "pcm_s16be", "-f", "mp4", self.root / "pcm.mp4"],
                               capture_output=True)
        if probe.returncode:
            self.skipTest("FFmpeg cannot mux stereo LPCM into MP4")
        path = self.root / "scene.png"
        Image.new("RGB", (192, 108), "green").save(path)
        args = Namespace(output=self.root, preset="hd25", window="full", pan=False,
                         sdma=True, limit=1)
        sent = []
        session = Session(args, path, lambda payload: sent.append(len(payload)))
        self.addCleanup(session.clear)

        def event(key, ms):
            session.event(f"{key} 5 {ms * 1000000} 216000 1024 128 683\n".encode())

        with redirect_stdout(io.StringIO()):
            event("P", 0)
            self.assertFalse(sent)
            event("R", 10)
            event("V", 90)
            event("R", 210)
            self.assertEqual(session.last.frames, 5)
            self.assertAlmostEqual(session.last.info["audio_seconds"], 0.2, places=6)
            self.assertFalse(session.last.video.exists())
            self.assertEqual(session.last.info["card"]["transport"], "qtest-sdhci")
            self.assertEqual(sent[-1], 1)
            session.last.clip.unlink()
            event("P", 400)
            self.assertEqual(sent[-1], 1 + 640 * 480 * 4)
            event("V", 600)
            self.assertIsNone(session.playing)
            self.assertEqual(sent[-1], 1)
            event("R", 800)
            video = session.recording.video
            event("X", 900)
            self.assertIsNone(session.recording)
            self.assertFalse(video.exists())
            self.assertEqual(sent[-1], 1)


class Link(Scratch):
    def test_virtual_clock_and_display(self):
        kernel = self.root / "empty"
        kernel.write_bytes(bytes(4096))
        link, qmp = self.root / "link", self.root / "qmp"
        with socket.socket(socket.AF_UNIX) as listener:
            listener.bind(str(link))
            listener.settimeout(6)
            listener.listen(1)
            proc = subprocess.Popen([
                QEMU, "-accel", "qtest", "-qtest", "stdio", "-qtest-log", "none",
                "-M", "sony-a7r2,research-hle=on", "-m", "1024M", "-kernel", kernel,
                "-display", "none", "-serial", "null", "-global", "cxd90014-vph.cpu-sync=off",
                "-chardev", f"socket,id=film,path={link}",
                "-global", "cxd90014-vph.movie-link=film",
                "-qmp", f"unix:{qmp},server=on,wait=off"],
                stdin=subprocess.PIPE, stdout=subprocess.PIPE)
            try:
                with listener.accept()[0] as film, socket.socket(socket.AF_UNIX) as control:
                    film.settimeout(6)
                    control.settimeout(6)
                    for attempt in range(100):
                        try:
                            control.connect(str(qmp))
                            break
                        except (FileNotFoundError, ConnectionRefusedError):
                            if attempt == 99:
                                raise
                            time.sleep(0.01)
                    with control.makefile("rb") as reader, film.makefile("rb") as events:
                        self.assertIn("QMP", json.loads(reader.readline()))

                        def request(command, **args):
                            control.sendall(json.dumps(dict(execute=command,
                                                            arguments=args)).encode() + b"\n")
                            while True:
                                reply = json.loads(reader.readline())
                                if "event" not in reply:
                                    self.assertIn("return", reply)
                                    return reply["return"]

                        def frame():
                            path = self.root / "panel.ppm"
                            request("screendump", filename=str(path))
                            return path.read_bytes()[-3:]

                        def expect(kind):
                            line = events.readline().split()
                            while line[0] == b"X":
                                line = events.readline().split()
                            self.assertEqual(line[0], kind)
                            self.assertEqual(len(line), 7)
                            self.assertGreater(int(line[2]), 0)

                        request("qmp_capabilities")
                        proc.stdin.write(b"clock_step 41000000\n")
                        proc.stdin.flush()
                        self.assertTrue(proc.stdout.readline().startswith(b"OK"))
                        expect(b"V")
                        for k in ("r", "p"):
                            request("input-send-event", events=[
                                dict(type="key", data=dict(down=down, key=dict(type="qcode", data=k)))
                                for down in (True, True, False)])
                            expect(k.upper().encode())
                        original = frame()
                        payload = b"\x01" + b"\x45\x31\xeb\0" * (640 * 480)
                        film.sendall(payload[:90])
                        self.assertEqual(frame(), original)
                        film.sendall(payload[90:])
                        for wanted in (b"\xeb\x31\x45", original):
                            if wanted == original:
                                film.sendall(b"\0")
                            for _ in range(30):
                                if frame() == wanted:
                                    break
                                time.sleep(0.01)
                            self.assertEqual(frame(), wanted)
            finally:
                proc.terminate()
                proc.wait(timeout=5)
                proc.stdin.close()
                proc.stdout.close()


if __name__ == "__main__":
    unittest.main()

#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run QEMU with an opt-in host recorder. R toggles recording, P plays the last card."""
import argparse
from pathlib import Path
import shutil
import socket
import subprocess
import tempfile

from PIL import Image, ImageDraw, ImageFont

from a7r2_codec import MODES, Recorder
from a7r2_movie_card import extract
from a7r2_scene import prepare

NS = 1_000_000_000
SIZE = (640, 360)


def due(elapsed_ns, fps):
    """Index of the latest frame at the given guest time, starting at zero."""
    return elapsed_ns * fps.numerator // (NS * fps.denominator)


def playback(take):
    """Always play the card, even if the loose MP4 has disappeared."""
    with tempfile.TemporaryDirectory(dir=take.folder) as tmp:
        copy = Path(tmp) / "play.mp4"
        if extract(take.card, copy) != take.info["card"]["sha256"]:
            raise ValueError("card changed since recording")
        process = subprocess.Popen([
            "ffmpeg", "-nostdin", "-v", "error", "-xerror", "-i", str(copy),
            "-map", "0:v:0", "-vf", "scale=640:360", "-pix_fmt", "rgb24",
            "-f", "rawvideo", "pipe:1"], stdout=subprocess.PIPE)
        try:
            for _ in range(take.frames):
                data = process.stdout.read(640 * 360 * 3)
                if len(data) != 640 * 360 * 3:
                    raise ValueError("truncated decoded frame")
                yield Image.frombytes("RGB", SIZE, data)
            if process.stdout.read(1) or process.wait(timeout=10):
                raise ValueError("unexpected playback length or decoder error")
        finally:
            if process.poll() is None:
                process.kill()
            process.stdout.close()
            process.wait()


def panel(frame, state, take, number):
    image = Image.new("RGB", (640, 480), "#0b131e")
    image.paste(frame.resize(SIZE, Image.Resampling.BILINEAR), (0, 60))
    pen = ImageDraw.Draw(image)
    try:
        font = ImageFont.load_default(size=19)
    except TypeError:
        font = ImageFont.load_default()
    color = {"REC": "#ff594f", "SAVING": "#ffbf59", "PLAY": "#69e8c9"}[state]
    pen.ellipse((20, 21, 36, 37), fill=color)
    pen.text((48, 18), "HOST HLE   " + state, fill=color, font=font)
    mode = take.mode
    pen.text((320, 18), f"{mode.width} x {mode.height}    {float(mode.fps):.2f}p",
             fill="white", font=font)
    pen.text((20, 438), f"{mode.mbps} Mbps   /   {take.info['window'].upper()}   /   "
             f"{number / float(mode.fps):.2f} s", fill="white", font=font)
    pen.text((455, 438), {"REC": "R   STOP", "PLAY": "P   RETURN", "SAVING": "VERIFY"}[state],
             fill=color, font=font)
    return b"\x01" + image.tobytes("raw", "BGRX")


class Session:
    def __init__(self, args, scene, send):
        self.args, self.scene, self.send = args, scene, send
        self.recording = self.last = self.playing = None
        self.fps = MODES[args.preset].fps
        self.limit = int(args.limit * self.fps)
        self.start = self.previous = 0

    def clear(self):
        if self.playing is not None:
            self.playing.close()
            self.playing = None
        if self.recording is not None:
            self.recording.cancel()
            self.recording = None

    def finish(self, now):
        take = self.recording
        take.info["stop_ns"] = now
        self.send(panel(take.sensor.frame(take.frames - 1), "SAVING", take, take.frames))
        result = take.finish(sdma=self.args.sdma)
        self.last, self.recording = take, None
        print(f"HOST HLE SAVED {take.folder} {take.frames} frames "
              f"{result['video_Mbps']:.3f} Mbps", flush=True)
        self.send(b"\0")

    def event(self, line):
        fields = line.split()
        if len(fields) != 7 or fields[0] not in (b"V", b"X", b"R", b"P"):
            raise ValueError("bad QEMU movie event")
        key = fields[0]
        tick, now, divider, row, gap, last = map(int, fields[1:])
        if key == b"X" or now < self.previous:
            self.clear()
            self.send(b"\0")
        if self.recording and now - self.previous > 2 * NS:
            raise ValueError("SYSV gap exceeds two seconds")
        self.previous = now
        if key == b"R" and not self.playing:
            if self.recording:
                # Include frames strictly before the stop edge.
                goal = min(self.limit, due(max(0, now - self.start - 1), self.fps) + 1)
                while self.recording.frames < goal:
                    self.recording.push()
                self.finish(now)
                return
            a = self.args
            self.recording = Recorder(a.output, self.scene, a.preset, a.window, a.pan)
            self.start = now
            self.recording.info.update(start_ns=now, start_tick=tick,
                                       sysv_divider=divider, ch51=[row, gap, last])
            print("HOST HLE REC", a.preset, now, flush=True)
        elif key == b"P" and not self.recording:
            if self.playing:
                self.clear()
                self.send(b"\0")
                return
            if self.last is None:
                print("No completed host take", flush=True)
                return
            self.start, self.shown = now, 0
            self.playing = playback(self.last)
            print("HOST HLE PLAY", self.last.card, flush=True)
        index = due(now - self.start, self.fps)
        if self.recording:
            take = self.recording
            frame = None
            while take.frames <= index and take.frames < self.limit:
                frame = take.push()
            if frame is not None:
                self.send(panel(frame, "REC", take, take.frames - 1))
            if take.frames == self.limit:
                self.finish(now)
        elif self.playing:
            frame = None
            while self.shown <= index:
                frame = next(self.playing, None)
                if frame is None:
                    self.clear()
                    self.send(b"\0")
                    print("HOST HLE END", self.shown, flush=True)
                    return
                self.shown += 1
            if frame is not None:
                self.send(panel(frame, "PLAY", self.last, self.shown - 1))


def run(args, tmp):
    ppm, pgm = prepare(args.photo, tmp)
    script = Path(__file__).resolve().with_name("run_a7r2.sh")
    path = str(tmp / "film.sock")
    with socket.socket(socket.AF_UNIX) as listener:
        listener.bind(path)
        listener.listen(1)
        listener.settimeout(0.5)
        proc = subprocess.Popen([
            str(script), "-icount", "shift=1,sleep=off",
            "-M", "still-capture=on,sd-uhs-u3=on,still-source=file:" + str(ppm),
            "-global", "cxd90014-aif.lv-source=file:" + str(pgm),
            "-chardev", "socket,id=film,path=" + path,
            "-global", "cxd90014-vph.movie-link=film", *args.qemu_args])
        try:
            for _ in range(60):
                try:
                    conn, _ = listener.accept()
                    break
                except socket.timeout:
                    if proc.poll() is not None:
                        return proc.returncode or 1
            else:
                raise TimeoutError("QEMU did not connect to the movie link")
            with conn, conn.makefile("rb") as reader:
                session = Session(args, ppm, conn.sendall)
                try:
                    while line := reader.readline(128):
                        session.event(line)
                finally:
                    session.clear()
            return proc.wait(timeout=10)
        finally:
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--preset", choices=MODES, default="hd25")
    parser.add_argument("--window", choices=("full", "s35"), default="full")
    parser.add_argument("--pan", action="store_true")
    parser.add_argument("--sdma", action="store_true",
                        help="write and verify clip sectors through a second QEMU SDHCI board")
    parser.add_argument("--output", type=Path, default=Path("artifacts/movies"))
    parser.add_argument("--limit", type=int, default=30, help="maximum seconds, 1 to 120")
    parser.add_argument("photo", type=Path)
    parser.add_argument("qemu_args", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    if not 1 <= args.limit <= 120:
        parser.error("--limit must be 1 to 120")
    if not all(shutil.which(x) for x in ("ffmpeg", "ffprobe")):
        parser.error("install FFmpeg with libx264, MP4 LPCM and ffprobe")
    with tempfile.TemporaryDirectory(dir="/tmp", prefix="r2-") as tmp:
        return run(args, Path(tmp))


if __name__ == "__main__":
    raise SystemExit(main())

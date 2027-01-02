#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host codec and file validation for the opt-in ILCE-7RM2 movie experiment."""
from dataclasses import dataclass
from fractions import Fraction
import json
from pathlib import Path
import subprocess
import tempfile

from PIL import Image, ImageOps
from a7r2_movie_card import publish, extract


@dataclass(frozen=True)
class Mode:
    width: int
    height: int
    fps: Fraction
    mbps: int


MODES = {
    "hd24": Mode(1920, 1080, Fraction(24000, 1001), 50),
    "hd25": Mode(1920, 1080, Fraction(25), 50),
    "hd30": Mode(1920, 1080, Fraction(30000, 1001), 50),
    "hd50": Mode(1920, 1080, Fraction(50), 50),
    "hd60": Mode(1920, 1080, Fraction(60000, 1001), 50),
    "uhd24-60": Mode(3840, 2160, Fraction(24000, 1001), 60),
    "uhd24-100": Mode(3840, 2160, Fraction(24000, 1001), 100),
    "uhd25-60": Mode(3840, 2160, Fraction(25), 60),
    "uhd25-100": Mode(3840, 2160, Fraction(25), 100),
    "uhd30-60": Mode(3840, 2160, Fraction(30000, 1001), 60),
    "uhd30-100": Mode(3840, 2160, Fraction(30000, 1001), 100),
}


def verify(path, mode, frames):
    """Inspect the saved packets and strictly decode all video and audio."""
    streams = json.loads(subprocess.check_output([
        "ffprobe", "-v", "error", "-show_streams", "-of", "json", str(path)
    ]))["streams"]
    if len(streams) != 2:
        raise ValueError("expected one video and one audio stream")
    v, a = sorted(streams, key=lambda s: s["codec_type"], reverse=True)
    if (v["codec_name"], v["width"], v["height"], v["pix_fmt"],
        Fraction(v["avg_frame_rate"]), int(v["nb_frames"])) != (
            "h264", mode.width, mode.height, "yuv420p", mode.fps, frames):
        raise ValueError("video format, timing or frame count mismatch")
    if (a["codec_name"], int(a["sample_rate"]), a["channels"]) != ("pcm_s16be", 48000, 2):
        raise ValueError("expected stereo 48 kHz LPCM")
    if v["profile"] != "High" or v["color_space"] != "bt709":
        raise ValueError("expected H.264 High and BT.709")
    seconds = float(v["duration"])
    if abs(seconds - float(frames / mode.fps)) > 0.00001:
        raise ValueError("video duration does not match frame count")
    if abs(seconds - float(a["duration"])) > 1 / float(mode.fps):
        raise ValueError("audio drift exceeds one frame")
    subprocess.run(["ffmpeg", "-nostdin", "-loglevel", "error", "-xerror",
                    "-err_detect", "explode", "-i", str(path), "-map", "0:v:0",
                    "-map", "0:a:0", "-f", "null", "-"], check=True)
    return dict(frames=frames, seconds=seconds, fps=str(mode.fps), width=mode.width,
                height=mode.height, video_Mbps=int(v["bit_rate"]) / 1e6,
                target_Mbps=mode.mbps, audio=a["codec_name"], audio_seconds=float(a["duration"]),
                profile=v["profile"], level=v["level"])


class Sensor:
    """Share the normalized still scene. Window sizes are geometry hypotheses."""
    def __init__(self, source, mode, crop, pan):
        self.mode = mode
        self.pan = pan
        with Image.open(source) as im:
            image = ImageOps.exif_transpose(im).convert("RGB")
        if crop == "s35":
            w, h = image.size
            image = image.crop((w // 6, h // 6, w - w // 6, h - h // 6))
        elif crop != "full":
            raise ValueError("unknown sensor window")
        self.margin = mode.width // 12 if pan else 0
        self.plane = ImageOps.fit(image, (mode.width + self.margin, mode.height),
                                  method=Image.Resampling.LANCZOS)

    def frame(self, index):
        if not self.pan:
            return self.plane
        # A repeatable camera pan across the test scene. No panel graphics
        # are present in the pixels supplied to the encoder.
        period = 2 * round(self.mode.fps)
        x = self.margin * abs(index % (2 * period) - period) // period
        return self.plane.crop((x, 0, x + self.mode.width, self.mode.height))


class Recorder:
    """One output directory per take. Only validated takes have results.json."""
    def __init__(self, root, source, preset, crop, pan):
        self.mode = mode = MODES[preset]
        self.frames = 0
        self.sensor = Sensor(source, mode, crop, pan)
        self.info = {"preset": preset, "window": crop, "pan": pan,
                     "origin": "QEMU movie HLE / host FFmpeg", "synthetic_audio": True}
        root.mkdir(parents=True, exist_ok=True)
        self.folder = Path(tempfile.mkdtemp(prefix=preset + "-", dir=root))
        self.clip = self.folder / "C0001.MP4"
        self.video = self.folder / "video.tmp.mp4"
        self.card = self.folder / "movie.img"
        gop = round(mode.fps)
        rate = str(mode.mbps) + "M"
        # Match the requested frame rate, H.264 High, 8-bit 4:2:0, stereo
        # PCM and VBV target. No claim of Sony metadata or XAVC compliance.
        self.proc = subprocess.Popen([
            "ffmpeg", "-nostdin", "-v", "error", "-n", "-f", "rawvideo",
            "-pix_fmt", "rgb24", "-s", f"{mode.width}x{mode.height}",
            "-r", str(mode.fps), "-i", "pipe:0", "-map", "0:v:0",
            "-vf", "scale=out_color_matrix=bt709,format=yuv420p",
            "-colorspace", "bt709", "-color_primaries", "bt709", "-color_trc", "bt709",
            "-c:v", "libx264", "-preset", "veryfast", "-threads", "4",
            "-profile:v", "high", "-level:v", "5.1" if mode.width > 1920 else "4.2",
            "-g", str(gop), "-bf", "2", "-b:v", rate, "-maxrate", rate,
            "-bufsize", rate, "-x264-params", "nal-hrd=cbr:vbv-init=1:force-cfr=1:scenecut=0",
            "-movie_timescale", "240000", "-f", "mp4", str(self.video)],
            stdin=subprocess.PIPE)

    def push(self):
        image = self.sensor.frame(self.frames)
        self.proc.stdin.write(image.tobytes())
        self.frames += 1
        return image

    def cancel(self):
        if self.proc.poll() is None:
            self.proc.kill()
        self.proc.wait()
        if not self.proc.stdin.closed:
            self.proc.stdin.close()
        self.video.unlink(missing_ok=True)

    def finish(self, sdma=False):
        if not self.frames:
            self.cancel()
            raise ValueError("no frame received")
        try:
            self.proc.stdin.close()
            if self.proc.wait(timeout=90):
                raise RuntimeError("FFmpeg could not finalize the video")
            # At the stop edge the video length is known. Trim the silence
            # to whole sample frames, independent of encoder lookahead or
            # how far the lavfi producer ran ahead of the input pipe.
            samples = round(self.frames * 48000 / self.mode.fps)
            subprocess.run([
                "ffmpeg", "-nostdin", "-v", "error", "-n", "-i", str(self.video),
                "-f", "lavfi", "-i", "anullsrc=channel_layout=stereo:sample_rate=48000",
                "-map", "0:v:0", "-map", "1:a:0", "-c:v", "copy",
                "-af", f"atrim=end_sample={samples}", "-c:a", "pcm_s16be",
                "-movie_timescale", "240000", "-movflags", "+faststart",
                "-metadata", "comment=ILCE-7RM2 synthetic movie HLE",
                "-f", "mp4", str(self.clip)], check=True, timeout=90)
        finally:
            self.cancel()
        info = self.info
        info["card"] = publish(self.clip, self.card, sdma)
        with tempfile.TemporaryDirectory(dir=self.folder) as tmp:
            copy = Path(tmp) / "readback.mp4"
            if extract(self.card, copy) != info["card"]["sha256"]:
                raise ValueError("card read-back mismatch")
            info.update(verify(copy, self.mode, self.frames))
        info["mux_Mbps"] = info["card"]["bytes"] * 8e-6 / info["seconds"]
        (self.folder / "results.json").write_text(json.dumps(info, indent=2) + "\n")
        return info

#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check a closed PAL test card against the independent Beaune AVC export."""

import argparse
from fractions import Fraction
import hashlib
import json
from pathlib import Path
import subprocess

from a7r2_beaune_avc import START, unpack_nals
from a7r2_movie_card import extract


def verify_frames(hashes, count, moving_bars, *, inter=False):
    if not count or len(hashes) != count:
        raise ValueError("Expected one decoded frame per video packet")
    if not moving_bars:
        if len(set(hashes)) != 1:
            raise ValueError("Expected a fixed image")
        return
    from a7r2_beaune_bars import MovingBars
    from a7r2_beaune_video import WIDTH, HEIGHT
    bars = MovingBars(inter=inter)
    pixels = WIDTH * HEIGHT
    for i, actual in enumerate(hashes):
        scene = bars.at(i)
        digest = hashlib.md5(memoryview(scene.luma)[:pixels])
        digest.update(memoryview(scene.chroma)[:pixels // 2])
        if actual != digest.hexdigest():
            raise ValueError(f"Unexpected NV12 samples in presentation frame {i}")


def check_sequence(decode, directory, count):
    """Compare every active NV12 byte against its display-order VDI source."""
    import math
    from PIL import Image, ImageChops
    from a7r2_beaune_inter import Sequence
    from a7r2_beaune_video import WIDTH, HEIGHT

    sequence = Sequence(directory)
    size = WIDTH * HEIGHT
    frame_bytes = size * 3 // 2
    worst = 0
    args = decode + ["-map", "0:v:0", "-fps_mode", "passthrough", "-pix_fmt", "nv12",
                     "-f", "rawvideo", "-"]
    with subprocess.Popen(args, stdout=subprocess.PIPE) as process:
        try:
            for i in range(count):
                data = process.stdout.read(frame_bytes)
                if len(data) != frame_bytes:
                    raise ValueError("Missing decoded frame")
                scene = sequence.at(i)
                raw = scene.luma[:size] + scene.chroma[:size // 2]
                planes = [Image.frombytes("L", (WIDTH, HEIGHT * 3 // 2), buf)
                          for buf in (data, raw)]
                histogram = ImageChops.difference(*planes).histogram()
                error = sum(n * delta ** 2 for delta, n in enumerate(histogram))
                worst = max(worst, error)
                if error > frame_bytes * 255 ** 2 / 1000:
                    raise ValueError(f"Frame {i} below 30 dB against VDI input")
            if process.stdout.read(1) or process.wait():
                raise ValueError("Excess frames or AVC decoder failure")
        finally:
            if process.poll() is None:
                process.kill()
    return dict(compared_frames=count, min_nv12_psnr_db=(
        round(10 * math.log10(frame_bytes * 255 ** 2 / worst), 2) if worst else "lossless"))


def check_clip(movie, stream, *, moving_bars=False, inter=False, wav_input=None, frames_dir=None):
    if frames_dir and moving_bars:
        raise ValueError("Choose a single input for verification")
    if inter and not moving_bars:
        raise ValueError("Inter bars require moving bars")
    probe = json.loads(subprocess.check_output([
        "ffprobe", "-v", "error", "-show_streams", "-show_packets", "-of", "json", str(movie)
    ]))
    video, = [s for s in probe["streams"] if s["codec_type"] == "video"]
    audio, = [s for s in probe["streams"] if s["codec_type"] == "audio"]
    if (video["codec_name"], video["width"], video["height"],
            Fraction(video["avg_frame_rate"])) != ("h264", 3840, 2160, 25):
        raise ValueError("Expected UHD AVC at 25 fps")
    if (audio["codec_name"], int(audio["sample_rate"]), audio["channels"]) != (
            "pcm_s16be", 48000, 2):
        raise ValueError("Expected 48 kHz stereo LPCM")

    packets = [p for p in probe["packets"] if p["stream_index"] == video["index"]]
    duration = Fraction(len(packets), 25)
    if not packets or any(s["duration_ts"] * Fraction(s["time_base"]) != duration
                          for s in (video, audio)):
        raise ValueError("Missing packets or inconsistent track durations")
    pts = sorted(p["pts"] * Fraction(video["time_base"]) for p in packets)
    if any(t != Fraction(i, 25) for i, t in enumerate(pts)):
        raise ValueError("Discontinuous video presentation times")

    # Compare only the VCL units. The muxer can move parameter sets to avcC.
    expected = iter(n for n in stream.read_bytes().split(START) if n and n[0] & 31 in (1, 5))
    with movie.open("rb") as src:
        for i, packet in enumerate(packets):
            src.seek(int(packet["pos"]))
            units = unpack_nals(src.read(int(packet["size"])))
            slices = [n for n in units if n[0] & 31 in (1, 5)]
            if len(slices) != 8 or any(n != next(expected, None) for n in slices):
                raise ValueError(f"Unexpected AVC slices in video packet {i}")
    if next(expected, None) is not None:
        raise ValueError("Unmuxed slices at the end of the AVC export")

    decode = ["ffmpeg", "-nostdin", "-v", "error", "-xerror", "-err_detect", "explode",
              "-i", str(movie)]
    if frames_dir:
        image_counts = check_sequence(decode, frames_dir, len(packets))
    else:
        fmt = ["-pix_fmt", "nv12"] if moving_bars else []
        frames = subprocess.check_output(decode + ["-map", "0:v:0", *fmt, "-f", "framemd5", "-"])
        hashes = [line.split()[-1].decode() for line in frames.splitlines() if line.startswith(b"0,")]
        verify_frames(hashes, len(packets), moving_bars, inter=inter)
        image_counts = (dict(matched_nv12_frames=len(hashes), distinct_frames=len(set(hashes)))
                        if moving_bars else dict(frame_md5=hashes[0]))
    pcm = subprocess.check_output(decode + ["-map", "0:a:0", "-f", "s16le", "-"])
    if len(pcm) != duration * 48000 * 4:
        raise ValueError("Unexpected decoded PCM length")
    if wav_input:
        from a7r2_beaune_pcm import wave_source, swap_samples, FRAME_BYTES
        # The 4.01 input worker ramps the first 5 ms. Compare every
        # following sample with the original WAV including zero padding.
        with wave_source(wav_input) as source:
            for off in range(0, len(pcm), FRAME_BYTES):
                data = pcm[off:off + FRAME_BYTES]
                raw = swap_samples(source(off // FRAME_BYTES))[:len(data)]
                start = 240 * 4 if not off else 0
                if raw[start:] != data[start:]:
                    raise ValueError(f"WAV mismatch in block {off // FRAME_BYTES}")
        if not any(pcm):
            raise ValueError("No signal in recorded PCM")
        audio_counts = dict(stereo_pairs=len(pcm) // 4, matched_after_fade=len(pcm) // 4 - 240)
    else:
        if any(pcm):
            raise ValueError("Unexpected non-silent sample")
        audio_counts = dict(silent_stereo_pairs=len(pcm) // 4)
    metadata = [s for s in probe["streams"] if s["codec_tag_string"] == "rtmd"]
    if metadata:
        track, = metadata
        times = [p["pts"] * Fraction(track["time_base"]) for p in probe["packets"]
                 if p["stream_index"] == track["index"]]
        if times != pts:
            raise ValueError("RTMD and video presentation times differ")
        audio_counts["rtmd_frames"] = len(times)
    return dict(seconds=float(duration), frames=len(packets), matched_slices=8 * len(packets),
                **image_counts,
                video_bps=int(video["bit_rate"]), **audio_counts)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("card", type=Path, help="closed 4 GiB test image")
    parser.add_argument("--clip-number", type=int, default=1,
                        help="XAVC S clip number, e.g. 2 for C0002.MP4")
    parser.add_argument("stream", type=Path, help="matching --avc-probe Annex B export")
    parser.add_argument("output", type=Path, help="new path for the unmodified MP4")
    parser.add_argument("--moving-bars", action="store_true",
                        help="check every decoded NV12 picture against its input in display order")
    parser.add_argument("--inter-bars", action="store_true", help="check the P-skip pattern")
    parser.add_argument("--frames", type=Path, help="compare decoded pictures to a VDI sequence")
    parser.add_argument("--wav-input", type=Path, help="validate capture audio after the startup ramp")
    args = parser.parse_args()
    digest = extract(args.card, args.output, clip_number=args.clip_number)
    result = check_clip(args.output, args.stream, moving_bars=args.moving_bars,
                        inter=args.inter_bars, wav_input=args.wav_input, frames_dir=args.frames)
    print(json.dumps(dict(mp4_sha256=digest, **result), indent=2))


if __name__ == "__main__":
    main()

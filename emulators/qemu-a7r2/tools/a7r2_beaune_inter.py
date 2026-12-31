# SPDX-License-Identifier: GPL-2.0-or-later
"""Motion-compensated UHD VDI input for the Beaune 4.01 AVC probe."""

import hashlib
import re
import struct
import subprocess

from a7r2_beaune_avc import COLUMNS, CUTS, PPS_SHA256, SCALING, Picture, aligned, ue
from a7r2_beaune_video import Scene, WIDTH

# Inter matrices from the same PPS 3 as SCALING. Disable adaptive choices
# which would change the active reference lists, slice QP or CABAC init.
PARAMS = (SCALING + ":cqm4py=12,16,18,20,16,18,20,22,18,20,22,24,20,22,24,20:"
          "cqm4pc=10,16,24,32,16,24,32,40,24,32,40,48,32,40,48,64:"
          "cqm8p=12,14,16,17,18,19,20,26,14,16,17,18,19,20,21,27,"
          "16,17,18,19,20,21,22,28,17,18,19,20,21,22,23,30,"
          "18,19,20,21,22,23,24,31,19,20,21,22,23,23,22,29,"
          "20,21,22,23,24,22,20,26,26,27,28,30,31,29,26,30:"
          "bframes=2:b-adapt=0:b-pyramid=none:weightp=0:weightb=0:ref=1:"
          "direct=spatial:no-deblock=1:ipratio=1:pbratio=1:open-gop=1:"
          "scenecut=0:psy=0:aud=1")


class Sequence:
    """Cycle through stills in filename order. No pre-encoded input."""

    def __init__(self, directory):
        self.paths = sorted(p for p in directory.iterdir() if p.is_file()
                            and p.suffix.lower() in {".jpg", ".jpeg", ".png", ".webp"})
        if len(self.paths) < 2:
            raise ValueError("Expected at least two scene images")

    def at(self, index):
        return Scene.load(self.paths[index % len(self.paths)])


def header(first, kind, number, poc, idr, *, sony):
    # Both SPSs have 4 frame_num bits and 5 POC bits. x264 uses QP 23
    # in PPS 0. Encode the same QP as a delta of -3 against Sony PPS 3.
    bits = ue(first) + ue({"I": 7, "P": 5, "B": 6}[kind]) + ue(3 if sony else 0)
    bits += f"{number & 15:04b}" + ("1" if idr else "") + f"{poc & 31:05b}"
    bits += "00" if idr else {"I": "0", "P": "0001", "B": "10001"}[kind]
    bits += ue(6 if sony else 0) + ue(1)
    return bytes([0x65 if idr else 1 if kind == "B" else 0x41]) + aligned(bits)


def encode_strip(scenes, top, bottom, keyint):
    # Model the two grids separately so every reference uses exactly the
    # same row coordinates as the picture it predicts. Never splice an
    # intra slice from a different reference chain into an inter picture.
    raw = bytearray()
    for scene in scenes:
        for plane, stride in ((scene.luma, 16 * WIDTH), (scene.chroma, 8 * WIDTH)):
            raw.extend(memoryview(plane)[top * stride:bottom * stride])
    output = subprocess.check_output([
        "ffmpeg", "-nostdin", "-v", "error", "-f", "rawvideo", "-pix_fmt", "nv12",
        "-s", f"{WIDTH}x{16 * (bottom - top)}", "-framerate", "25", "-i", "pipe:0",
        "-pix_fmt", "yuv420p", "-c:v", "libx264", "-threads", "1", "-preset", "veryfast",
        "-qp", "23", "-x264-params", f"{PARAMS}:keyint={keyint}:slice-max-mbs={17 * COLUMNS}",
        "-f", "h264", "pipe:1"], input=raw, timeout=60)
    pictures = []
    checked = False
    for nal in re.split(rb"\x00\x00\x00?\x01", output)[1:]:
        kind = nal[0] & 31
        if kind == 8:
            # Replacing the equal-length PPS prefix adjusts just id,
            # nal_ref_idc and pic_init_qp_minus26. Check all scaling lists.
            if (not nal.startswith(bytes.fromhex("68ee0fce")) or
                    hashlib.sha256(bytes.fromhex("2826e3ce") + nal[4:]).hexdigest() != PPS_SHA256):
                raise ValueError("Incompatible x264 PPS or quantization matrices")
            checked = True
        elif kind == 9:
            pictures.append([])
        elif kind in (1, 5):
            if not checked or not pictures:
                raise ValueError("Missing x264 parameter sets or delimiter")
            pictures[-1].append(nal)
    if len(pictures) != len(scenes) or any(len(p) != (bottom - top + 16) // 17
                                           for p in pictures):
        raise ValueError("Unexpected x264 strip layout")
    return pictures


class InterEncoder:
    """Recreate at most one GOP of references from completed VDI captures."""

    def __init__(self, gop):
        self.gop = gop
        self.history = []
        self.pending = {}
        self.anchor = -1

    def picture(self, video, frame, scene, kind, number, poc, idr):
        if kind != "B":
            if self.pending:
                raise ValueError("Unconsumed B pictures before anchor")
            first = frame - 2 if idr else self.anchor + 1
            available = dict(video.captured.values())
            if (not 0 <= frame - first <= 2 or
                    any(i not in available for i in range(first, frame + 1))):
                raise ValueError("Missing reordered VDI input")
            incoming = [available[i] for i in range(first, frame + 1)]
            # At an IDR the two leading B pictures both reference the
            # single future I. Give x264 identical I references on both
            # sides, then discard its extra initial I.
            history = [scene] if idr else self.history
            keyint = 3 if idr else self.gop
            group = history + incoming
            anchor = len(group) - 1
            top = encode_strip(group, 0, CUTS[1], keyint)
            rest = encode_strip(group, CUTS[1], CUTS[-1], keyint)
            # The encoder returns the anchor first, followed by its
            # earlier B pictures. Only the current VDI job can consume one.
            for j, value in enumerate([scene, *incoming[:-1]]):
                index = len(history) + j
                src_num = (anchor + 2) // 3 + int(j != 0)
                key = frame if not j else first + j - 1
                src_poc = 2 * (anchor + key - frame)
                self.pending[key] = (value, "B" if j else kind, src_num, src_poc,
                                     top[index] + rest[index])
            self.anchor = frame
            self.history = [scene] if kind == "I" else group
        if frame not in self.pending:
            raise ValueError("Unmatched VDI picture")
        source, expected, src_num, src_poc, slices = self.pending.pop(frame)
        if source is not scene or kind != expected:
            raise ValueError("VDI changed after prediction")
        parts = []
        for i, nal in enumerate(slices):
            local = max(0, i - 1) * 17 * COLUMNS
            old = header(local, kind, src_num, src_poc, False, sony=False)
            if not nal.startswith(old) or len(nal) <= len(old):
                raise ValueError(f"Unexpected x264 {kind} header at slice {i}")
            new = header(CUTS[i] * COLUMNS, kind, number, poc, idr, sony=True)
            data = new + nal[len(old):]
            parts.append(struct.pack(">I", len(data)) + data)
        return Picture(tuple(parts))

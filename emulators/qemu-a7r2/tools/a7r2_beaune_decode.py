# SPDX-License-Identifier: GPL-2.0-or-later
"""Bounded FFmpeg reference surfaces for 4.01 UHD25 decoder requests."""

import json
import subprocess
import tempfile

from a7r2_beaune_video import WIDTH, HEIGHT

FRAME = WIDTH * HEIGHT * 3 // 2
MAX_FRAMES = 64


class Pictures:
    """Match display-order output to coded-order descriptors by packet offset."""

    def __init__(self, stream):
        if not 0 < len(stream) <= 0xAD0000:
            raise ValueError("Unexpected ESP window")
        info = json.loads(subprocess.check_output([
            "ffprobe", "-v", "error", "-f", "h264", "-read_intervals",
            f"%+#{MAX_FRAMES + 1}", "-show_entries",
            "frame=pkt_pos,pkt_size,width,height", "-of", "json", "-"],
            input=stream, timeout=30))["frames"]
        if not 1 <= len(info) <= MAX_FRAMES:
            raise ValueError("Unsupported playback length")
        self.positions = {}
        for i, item in enumerate(info):
            if (item["width"], item["height"]) != (WIDTH, HEIGHT):
                raise ValueError("Unsupported decoded dimensions")
            self.positions[int(item["pkt_pos"]), int(item["pkt_size"])] = i
        cursor = 0
        for start, size in sorted(self.positions):
            if start != cursor or size <= 0:
                raise ValueError("Discontinuous picture ranges")
            cursor += size
        if cursor != len(stream) or len(self.positions) != len(info):
            raise ValueError("Incomplete AVC picture map")
        self.file = tempfile.TemporaryFile()
        try:
            subprocess.run([
                "ffmpeg", "-nostdin", "-v", "error", "-xerror", "-err_detect", "explode",
                "-f", "h264", "-i", "-", "-frames:v", str(len(info)), "-fps_mode", "passthrough",
                "-pix_fmt", "nv12", "-f", "rawvideo", "-"],
                input=stream, stdout=self.file, timeout=60, check=True)
            if self.file.tell() != len(info) * FRAME:
                raise ValueError("Truncated AVC output")
        except BaseException:
            self.close()
            raise

    def picture(self, start, size):
        if (start, size) not in self.positions:
            raise ValueError(f"Unmatched AVC range {start:#x}+{size:#x}")
        self.file.seek(FRAME * self.positions[start, size])
        frame = self.file.read(FRAME)
        if len(frame) != FRAME:
            raise ValueError("Short decoder read")
        return frame

    def close(self):
        self.file.close()


def store_picture(c, jobs, frame):
    """Stage the four MBP partitions by device address for a VDO consumer.

    These are accelerator offsets. Adding RAM_BASE to each scaled offset
    would overwrite the ESP stream with the third picture's chroma.
    """
    if len(frame) != FRAME or set(jobs) != {0, 1}:
        raise ValueError("Incomplete AVC picture")
    ranges = []
    row = 0
    selected = None
    for index in (0, 1):
        words = jobs[index]
        regs = c.workers[index].local
        ybase, dy, uvbase, duv = (regs[0x708 + 4 * index + j] for j in range(4))
        y, uv = words[4], words[6]
        slot, remainder = divmod(y - ybase, 2 * dy) if dy else (-1, 0)
        if ((ybase, uvbase) != (0x800000 * index, 0x400000 + index * 0x17E800)
                or (dy, duv) != (0x3FC00, 0x1FE00) or
                remainder or not 0 <= slot < 6 or uv != uvbase + slot * 2 * duv or
                selected not in (None, slot) or
                words[4:8] != (y, y + dy, uv, uv + duv) or
                not (0x800000 * index <= y <= 0x800000 * index + 0x400000 - 2 * dy and
                     0x400000 <= uv <= 0x6FD000 - 2 * duv)):
            raise ValueError(f"Unsupported MBP plane layout {index} {words[4:8]}")
        selected = slot
        end = row + regs[0x702]
        for bank, offset in enumerate((11, 15)):
            first, last = words[offset] >> 16, words[offset] & 65535
            if last == 65535:
                last = WIDTH * HEIGHT // 256
            if first != row or not 0 < last - first <= 34 * 240 or last % 240:
                raise ValueError("Discontinuous macroblock ranges")
            for base, step, plane, divisor in ((y, dy, 0, 1), (uv, duv, WIDTH * HEIGHT, 2)):
                src = plane + first * 256 // divisor
                n = (last - first) * 256 // divisor
                dst = 8 * (base + bank * step)
                if src + n > len(frame) or n > 8 * step:
                    raise ValueError("Invalid decoder plane size")
                ranges.append((dst, dst + n, src))
            row = last
        if row != end:
            raise ValueError("MBP macroblock count mismatch")
    ranges.sort()
    if row != WIDTH * HEIGHT // 256 or any(a[1] > b[0] for a, b in zip(ranges, ranges[1:])):
        raise ValueError("Overlapping or incomplete decoder output")
    view = memoryview(frame)
    return selected, {start // 8: view[src:src + end - start] for start, end, src in ranges}

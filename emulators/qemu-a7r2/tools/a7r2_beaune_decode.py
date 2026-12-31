# SPDX-License-Identifier: GPL-2.0-or-later
"""Decode one independently seekable 4.01 picture group at a time."""

import json
import re
import subprocess
import tempfile
import threading
import zlib

from a7r2_beaune_video import WIDTH, HEIGHT

FRAME = WIDTH * HEIGHT * 3 // 2
MAX_FRAMES = 24  # PAL reference interval, not a clip length
PREFIX = b"\x00\x00\x00\x01"


class _Window:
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
        # Keep the coded group on disk only while feeding FFmpeg. Compress
        # each decoded frame separately for random access in MBP job order.
        self.frames = []
        with tempfile.TemporaryFile() as src:
            src.write(stream)
            src.seek(0)
            args = [
                "ffmpeg", "-nostdin", "-v", "error", "-xerror", "-err_detect", "explode",
                "-f", "h264", "-i", "-", "-frames:v", str(len(info)), "-fps_mode", "passthrough",
                "-pix_fmt", "nv12", "-f", "rawvideo", "-"]
            with subprocess.Popen(args, stdin=src, stdout=subprocess.PIPE) as decoder:
                deadline = threading.Timer(60, decoder.kill)
                deadline.start()
                try:
                    for _ in info:
                        frame = decoder.stdout.read(FRAME)
                        if len(frame) != FRAME:
                            raise ValueError("Truncated AVC output")
                        self.frames.append(zlib.compress(frame, 1))
                    if decoder.stdout.read(1) or decoder.wait():
                        raise ValueError("Unexpected AVC output or decoder error")
                finally:
                    deadline.cancel()
                    if decoder.poll() is None:
                        decoder.kill()

    def picture(self, start, size):
        if (start, size) not in self.positions:
            raise ValueError(f"Unmatched AVC range {start:#x}+{size:#x}")
        frame = zlib.decompress(self.frames[self.positions[start, size]])
        if len(frame) != FRAME:
            raise ValueError("Short decoder read")
        return frame

    def close(self):
        self.frames.clear()


class Pictures:
    """A5000-style bounded lookahead. Keep parameter sets across IDRs.

    ESP supplies one complete access unit per command, except the initial
    parameter block. Persist only compressed data ahead of the MBP job.
    Each group has its own display order, including the two leading Bs.
    """
    def __init__(self, stream=None):
        self.groups = []
        self.headers = b""
        self.current = None
        self.positions = {}
        self.offset = self.display_base = 0
        if stream is not None:
            if not stream or len(stream) > 0xAD0000:
                raise ValueError("Unexpected ESP window")
            # Standalone input uses the same boundaries as the MIPS ESP.
            starts = [m.start() for m in re.finditer(PREFIX + b"\x09", stream)]
            if not starts:
                raise ValueError("Discontinuous picture ranges")
            for left, right in zip([0, *starts[1:]], [*starts[1:], len(stream)]):
                self.append(stream[left:right])

    def append(self, data):
        if not data.startswith(PREFIX) or len(data) > 2 << 20:
            raise ValueError("Invalid ESP unit")
        units = data.split(PREFIX)[1:]
        if not all(units):
            raise ValueError("Empty ESP NAL")
        types = [u[0] & 31 for u in units]
        if not self.groups and not self.display_base and not self.headers:
            self.headers = b"".join(PREFIX + u for u in units if u[0] & 31 in (7, 8))
            if len(self.headers) > 65536 or not {7, 8} <= set(types):
                raise ValueError("Missing or oversized decoder setup")
        # During a speed change the producer sends SPS/PPS separately
        # before each IDR. These bytes belong to the next MBP range.
        if not self.groups or 5 in types or ({7, 8} <= set(types) and 9 not in types):
            if not self.groups or self.groups[-1][2]:
                self.groups.append([self.offset, bytearray(), 0])
        group = self.groups[-1]
        group[2] += types.count(9)
        if group[2] > MAX_FRAMES or self.offset + len(data) - self.groups[0][0] > 0xAD0000:
            raise ValueError("ESP lookahead overflow or missing IDR")
        group[1].extend(data)
        self.offset += len(data)

    def picture(self, start, size):
        if not 0 <= start < start + size <= self.offset:
            raise ValueError("Unmatched AVC range")
        while len(self.groups) > 1 and start >= self.groups[1][0]:
            self.close_window()
            self.display_base += self.groups.pop(0)[2]
        if not self.groups or start < self.groups[0][0]:
            raise ValueError("Unmatched AVC range before active group")
        if (start, size) not in self.positions and self.current is None:
            base, data, count = self.groups[0]
            prefix = self.headers if base else b""
            self.current = _Window(prefix + data)
            if len(self.current.positions) != count:
                self.close_window()
                raise ValueError("Incomplete picture group")
            self.mapping = {}
            for (pos, n), index in self.current.positions.items():
                key = (base + max(pos - len(prefix), 0), n - (0 if pos else len(prefix)))
                self.mapping[key] = pos, n
                self.positions[key] = self.display_base + index
            self.decoded_end = base + len(data)
        if (start, size) not in self.positions:
            if self.decoded_end < self.groups[0][0] + len(self.groups[0][1]):
                # A short publication can later gain more B pictures.
                self.close_window()
                return self.picture(start, size)
            raise ValueError(f"Unmatched AVC range {start:#x}+{size:#x}")
        return self.current.picture(*self.mapping[start, size])

    def close_window(self):
        if self.current:
            self.current.close()
            self.current = None
        self.positions.clear()

    def close(self):
        self.close_window()
        self.groups.clear()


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

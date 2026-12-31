#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Experimental NV12 input for the 4.01 Beaune video controller."""

from dataclasses import dataclass
import struct

VDI = 0x5C00C000
MES = 0x5C00E000
COMMIT = 0x5C01E3FC
WIDTH, HEIGHT = 3840, 2160
PITCH_HEIGHT = 2176
Y_BYTES = WIDTH * PITCH_HEIGHT
RAM_BASE = 8 << 20
RAM_END = 128 << 20


@dataclass(frozen=True)
class MesGrid:
    """VDI and MES share the counts. Each group axis is padded in pairs."""

    columns: int
    rows: int
    groups_x: int
    groups_y: int

    @classmethod
    def from_size(cls, width, height, *, frame=True):
        # E3600024 separates the padded macroblock and group geometries.
        # Use 4.01's own shifts (0x8009a6e0, 0x8009a7c8) and pair rounding
        # (0x8009a9a0). No zero-as-256 interpretation on this interface.
        cols, rows = (width + 15) // 16, (height + 15) // 16
        if not (1 <= cols <= 255 and 1 <= rows <= 255):
            raise ValueError("MES dimensions exceed the byte counters")
        if cols > 128:
            dx, dy = 8, 2
        elif cols >= 46:
            dx, dy = 4, 4 if frame else 2
        else:
            dx, dy = 2, 2

        def paired(n, step):
            return 2 * ((n + 2 * step - 1) // (2 * step))

        return cls(cols, rows, paired(cols, dx), paired(rows, dy))

    @property
    def blocks(self):
        return self.rows << 8 | self.columns

    @property
    def groups(self):
        return self.groups_y << 8 | self.groups_x


# Only this profile has verified input buffers, scaling and interrupt timing.
UHD_GRID = MesGrid.from_size(WIDTH, HEIGHT)


def intra_satd(pixels, dc):
    """Model the 0x410 cost with 16 independent 4x4 Hadamard transforms."""
    def transform(a, b, c, d):
        return a + b + c + d, a + b - c - d, a - b + c - d, a - b - c + d

    total = 0
    for y in range(0, 256, 64):
        for x in range(y, y + 16, 4):
            rows = [transform(*(v - dc for v in pixels[i:i + 4]))
                    for i in range(x, x + 64, 16)]
            for col in zip(*rows):
                total += sum(map(abs, transform(*col)))
    return total >> 1


@dataclass(frozen=True)
class Scene:
    luma: bytes
    chroma: bytes
    reduced: bytes

    def __post_init__(self):
        if (len(self.luma), len(self.chroma), len(self.reduced)) != (
                Y_BYTES, Y_BYTES // 2, Y_BYTES // 16):
            raise ValueError("Expected a padded 3840 x 2160 scene")

    @classmethod
    def load(cls, path):
        from PIL import Image, ImageOps
        with Image.open(path) as image:
            rgb = ImageOps.exif_transpose(image).convert("RGB")
            y, cb, cr = ImageOps.fit(rgb, (WIDTH, HEIGHT)).convert("YCbCr").split()

        def padded(plane, width, height, rows):
            data = plane.resize((width, height), Image.Resampling.BOX).tobytes()
            return data + data[-width:] * rows

        # The measured pitches fit 2176 lines of Y and 1088 of interleaved
        # chroma. Linear NV12 and replicated bottom rows are assumptions.
        chroma = bytearray(Y_BYTES // 2)
        for i, plane in enumerate((cb, cr)):
            chroma[i::2] = padded(plane, WIDTH // 2, HEIGHT // 2, 8)
        return cls(padded(y, WIDTH, HEIGHT, 16), bytes(chroma),
                   padded(y, WIDTH // 4, HEIGHT // 4, 4))

    def monitor(self):
        """640 x 360 NV12 sampled from this VDI input, excluding padded lines."""
        def rows(plane, n, step):
            for y in range(0, n, 6):
                row = plane[y * WIDTH:(y + 1) * WIDTH]
                if step == 1:
                    yield row[::6]
                else:
                    uv = bytearray(640)
                    uv[::2], uv[1::2] = row[::12], row[1::12]
                    yield uv
        return b"".join(rows(self.luma, HEIGHT, 1)) + b"".join(rows(self.chroma, HEIGHT // 2, 2))


def destinations(y, uv, small):
    # Invert 0x800939ec..0x80093b88. Full planes use 8-byte units.
    # Quarter-size luma uses pairs of buffers with bit 23 selecting
    # the second 960 x 544 image in a pair.
    if any(not 0 <= value < 1 << 24 for value in (y, uv, small)):
        raise ValueError("Invalid VDI address")
    y = RAM_BASE + y * 8
    uv = RAM_BASE + uv * 8
    preview = RAM_BASE + (small & 0x7FFFFF) * 16 + (small >> 23) * (Y_BYTES // 16)
    if not (y + Y_BYTES <= uv and uv + Y_BYTES // 2 <= preview
            and preview + Y_BYTES // 16 <= RAM_END):
        raise ValueError("Unsupported VDI buffer layout")
    return y, uv, preview


class BlockProbe:
    """Optional hypotheses for the AVC work queue before the first bit count."""

    def __init__(self, video):
        self.video = video
        self.samples = []
        self.results = {}
        self.left = None
        self.cost = None
        self.motion = None
        self.row_costs = [0] * UHD_GRID.rows

    def analyze(self, core):
        # The observed prologue submits four 16x16 blocks before consuming
        # anything from 0x3d1. Do not extrapolate to the main coding loop.
        index = len(self.samples)
        if index >= 4 or self.results or self.cost is not None:
            return False
        regs = core.local
        if (regs.get(0x901) != UHD_GRID.blocks
                or regs.get(0x93F) != 1 or not self.video.last_planes):
            return False
        y, uv, _ = self.video.last_planes
        if (regs.get(0x910) != (y - RAM_BASE) // 8 or
                regs.get(0x912) != (uv - RAM_BASE) // 8):
            return False
        self.measure(core.cpu.beaune_ram, y, index)
        return True

    def measure(self, ram, y, index):
        row, column = divmod(index, WIDTH // 16)
        start = y + 16 * (row * WIDTH + column)
        pixels = b"".join(ram[i:i + 16] for i in range(start, start + 16 * WIDTH, WIDTH))
        mean = (sum(pixels) + 128) // 256
        activity = (sum(abs(p - mean) for p in pixels) + 128) // 256
        # Use the input edge as an approximation to reconstructed neighbors.
        dc = 128 if not column else (sum(self.left) + 8) // 16
        self.left = pixels[15::16]
        self.cost = sum(abs(p - dc) for p in pixels)
        # The MBP adds 0x410 >> 2 per block. 0x413 has a distinct
        # comparison and mode flag, so keep its original SAD estimate.
        self.satd = (128 * abs(pixels[0] - dc) if pixels.count(pixels[0]) == 256
                     else intra_satd(pixels, dc))
        if self.motion is not None:
            self.cost = self.motion[index]
        self.row_costs[row] += self.satd >> 2
        if index < 4:
            self.samples.append((mean, activity, self.cost))
        # 0x902 is used as a divisor after adding one, 0x903 is compared
        # with 180 and 0x905 indexes a 65-entry firmware table.
        self.results = {0x902: activity, 0x903: mean, 0x905: min(64, activity)}

    def ready(self, core, pc, key):
        if key == 0x901 and pc == 0x80018CB8:
            return self.analyze(core)
        if self.results or self.cost is None:
            return False
        if key == 0x404 and pc in (0x80018D84, 0x8001915C):
            return 0x466 in core.local
        if key == 0x407 and pc in (0x80018EA0, 0x80019344) and 0x476 in core.local:
            self.results = {0x410: self.satd, 0x413: self.cost}
            self.cost = None
            return True
        return False


class VideoInput:
    """The camera controls the order and reuse of the input buffers."""

    def __init__(self, scene):
        self.scene = scene
        self.frames = 0
        self.stopping = False
        self.comparisons = 0
        self.previews = {}
        self.captured = {}
        self.dynamic = hasattr(scene, "at")
        self.motion_queue = []
        self.motion_trace = None
        self.motion_search = None
        self.motion_by_slot = {}
        self.last_planes = None

    def capture(self, core):
        if (core.word(COMMIT) != 1 or core.word(VDI + 0x28) != 4
                or core.word(VDI + 0x188) != ((UHD_GRID.rows << 8) | 3)
                or core.word(VDI + 0x204) != UHD_GRID.groups):
            raise ValueError("Unsupported VDI capture configuration")
        small = core.word(VDI + 0x210)
        planes = destinations(core.word(VDI + 0x94), core.word(VDI + 0x18C), small)
        ram = core.cpu.beaune_ram
        scene = self.scene.at(self.frames) if self.dynamic else self.scene
        for addr, plane in zip(planes, (scene.luma, scene.chroma, scene.reduced)):
            ram[addr:addr + len(plane)] = plane
        self.previews[small] = (planes[2], scene.reduced, self.frames)
        self.motion_by_slot.pop(small, None)
        self.captured[planes[:2]] = (self.frames, scene)
        self.last_planes = planes
        self.frames += 1
        core.put(COMMIT, 0)
        # Direction-dependent parameter ports. The 4.01 reader checks bit
        # zero before it consumes the statistics. Region sums are unknown.
        for offset in (0x84, 0x104, 0x184):
            core.put(VDI + offset, 1)
        core.interrupt(1 << 20, 0x1000, VDI + 0x2C)
        core.dispatch_workers()

    def submit(self, core):
        if len(self.motion_queue) >= 2:
            raise ValueError("MES command FIFO full")
        words = struct.unpack(">15I", core.cpu.mem_read(MES + 0x280, 60))
        self.motion_queue.append(words)
        core.put(MES + 0x280, int(len(self.motion_queue) < 2))

    def compare(self, core):
        # The sequence encoder searches the full-resolution VDI planes.
        # Verify both quarter-scale buffers independently for MES.
        words = self.motion_queue[0]
        if (words[1:3] != (UHD_GRID.groups, 0x01000000 | UHD_GRID.blocks)
                or core.word(MES + 0x28) != 0x80):
            raise ValueError("Unsupported MES configuration")
        ram = core.cpu.beaune_ram
        for key in (words[4], words[6]):
            addr, reduced, _ = self.previews.get(key, (None, None, None))
            if addr is None or ram[addr:addr + len(reduced)] != reduced:
                raise ValueError("MES requires two valid captured reference images")
        reference = self.previews[words[4]][1]
        _, current, frame = self.previews[words[6]]
        if self.motion_trace:
            self.motion_trace(words, reference, current)
        if self.motion_search is not None:
            # 4.01 can search twice for one B picture. Keep the latest
            # completed comparison per destination, until VDI reuses it.
            costs = self.motion_search.costs(reference, current)
            if len(costs) != UHD_GRID.columns * UHD_GRID.rows:
                raise ValueError("Incomplete MES cost field")
            self.motion_by_slot[words[6]] = frame, costs
        self.motion_queue.pop(0)
        self.comparisons += 1
        core.put(MES + 0x280, 1)
        core.put(MES + 0x284, 1)
        # 0x800f44f4 reads two header words and five triples. Assume the
        # command tag is echoed. The model reports no motion candidates.
        core.cpu.mem_write(MES + 0x288, struct.pack(">I", words[0]) + bytes(64))
        core.interrupt(1 << 16, 0x1000, MES + 0x2C)
        core.dispatch_workers()

    def costs_for(self, frame):
        if self.motion_search is None:
            return None
        for number, costs in self.motion_by_slot.values():
            if number == frame:
                return costs
        raise ValueError(f"No MES comparison for VDI frame {frame}")

    def advance(self, core, *, resume=False):
        if not resume and core.word(COMMIT) and not core.dma_pending():
            self.capture(core)
        for _ in range(16):
            if not self.motion_queue or core.dma_pending():
                return
            self.compare(core)
        if self.motion_queue:
            raise ValueError("MES interrupt budget exceeded")

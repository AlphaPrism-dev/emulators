# SPDX-License-Identifier: GPL-2.0-or-later
"""Moving NV12 columns and a CABAC data path for PAL 4K.

Inspired by Oein's A5000 SA0 experiment (05742f1). Independent implementation
using H.264 tables 9-44, 9-45 and the context initialization for idc 0.
Each slice starts with one I_PCM seed per column. Horizontal and vertical
Intra16x16 prediction reproduce the rest without a transform residual.
"""
from functools import lru_cache
import math
import struct

from a7r2_beaune_avc import COLUMNS, CUTS, Picture, aligned, idr_header, inter_header, ue
from a7r2_beaune_video import WIDTH, PITCH_HEIGHT, Scene

LANES = 16
# All samples are >= 16 so replacing PCM bytes preserves emulation prevention.
LPS = bytes([
    128,176,208,240,128,167,197,227,128,158,187,216,123,150,178,205,
    116,142,169,195,111,135,160,185,105,128,152,175,100,122,144,166,
    95,116,137,158,90,110,130,150,85,104,123,142,81,99,117,135,
    77,94,111,128,73,89,105,122,69,85,100,116,66,80,95,110,
    62,76,90,104,59,72,86,99,56,69,81,94,53,65,77,89,
    51,62,73,85,48,59,69,80,46,56,66,76,43,53,63,72,
    41,50,59,69,39,48,56,65,37,45,54,62,35,43,51,59,
    33,41,48,56,32,39,46,53,30,37,43,50,29,35,41,48,
    27,33,39,45,26,31,37,43,24,30,35,41,23,28,33,39,
    22,27,32,37,21,26,30,35,20,24,29,33,19,23,27,31,
    18,22,26,30,17,21,25,28,16,20,23,27,15,19,22,25,
    14,18,21,24,14,17,20,23,13,16,19,22,12,15,18,21,
    12,14,17,20,11,14,16,19,11,13,15,18,10,12,15,17,
    10,12,14,16,9,11,13,15,9,11,12,14,8,10,12,14,
    8,9,11,13,7,9,11,12,7,9,10,12,7,8,10,11,
    6,8,9,11,6,7,9,10,6,7,8,9,2,2,2,2])
NEXT = bytes([0,0,1,2,2,4,4,5,6,7,8,9,9,11,11,12,
              13,13,15,15,16,16,18,18,19,19,21,21,22,22,23,24,
              24,25,26,26,27,27,28,29,29,30,30,30,31,32,32,33,
              33,33,34,34,35,35,35,36,36,36,37,37,37,38,38,63])


def colors(frame):
    """A traveling luminance wave with a rotating chroma phase."""
    for lane in range(LANES):
        phase = math.tau * (lane / LANES - frame / 96)
        yield (round(126 + 63 * math.cos(phase)), round(128 + 45 * math.sin(phase)),
               round(128 + 42 * math.cos(phase + 1.3)))


class MovingBars:
    def __init__(self, *, inter=False):
        self.inter = inter

    def at(self, frame):
        columns = list(colors(frame))
        if self.inter:
            still = list(colors(0))
            columns[:4], columns[-4:] = still[:4], still[-4:]
        width = WIDTH // LANES
        y = b"".join(bytes([v]) * width for v, _, _ in columns)
        uv = b"".join(bytes([u, v]) * (width // 2) for _, u, v in columns)
        return Scene(y * PITCH_HEIGHT, uv * (PITCH_HEIGHT // 2),
                     y[::4] * (PITCH_HEIGHT // 4))


class Cabac:
    def __init__(self, kind):
        self.out = bytearray()
        self.pending = self.partial = self.used = 0
        self.low, self.width, self.first = 0, 510, True
        self.state = {}
        qp = {"I": 15, "P": 18, "B": 20}[kind]
        for base, values in [
            (3, [(20,-15),(2,54),(3,74),(-28,127),(-23,104)]),
            (9, [(-1,54),(7,51),(23,33),(23,2),(21,0),(1,9)]),
            (17, [(5,57),(-13,78),(-11,65),(1,62)]),
            (24, [(18,64),(9,43),(29,0),(26,67),(16,90),(9,104),
                  (-46,127),(-20,104),(1,67),(-13,78),(-11,65),(1,62)]),
            (60, [(0,41)]), (64, [(-9,83),(4,86),(0,97),(-7,72)]),
            (85, [(-17,123),(-12,115),(-16,122),(-11,115)] if kind == "I" else
                 [(-7,92),(-5,89),(-7,96),(-13,108)])]:
            for i, (m, n) in enumerate(values):
                v = min(126, max(1, (m * qp >> 4) + n))
                self.state[base + i] = (max(v - 64, 63 - v), int(v >= 64))

    def bit(self, value):
        self.partial = self.partial * 2 + value
        self.used += 1
        if self.used == 8:
            self.out.append(self.partial)
            self.partial = self.used = 0

    def emit(self, bit):
        if not self.first:
            self.bit(bit)
        self.first = False
        for _ in range(self.pending):
            self.bit(1 - bit)
        self.pending = 0

    def normalize(self):
        while self.width < 256:
            if 256 <= self.low < 512:
                self.pending += 1
                self.low -= 256
            else:
                self.emit(self.low >> 9)
                self.low &= 511
            self.width *= 2
            self.low *= 2

    def bin(self, ctx, bit):
        p, mps = self.state[ctx]
        n = LPS[4 * p + ((self.width >> 6) & 3)]
        self.width -= n
        if bit == mps:
            self.state[ctx] = (min(62, p + 1), mps)
        else:
            self.low += self.width
            self.width = n
            self.state[ctx] = (NEXT[p], mps ^ (p == 0))
        self.normalize()

    def terminate(self, last):
        self.width -= 2
        if last:
            self.low += self.width
            self.width = 2
        self.normalize()
        if last:
            self.emit(self.low >> 9)
            self.bit((self.low >> 8) & 1)
            self.bit(1)
            while self.used:
                self.bit(0)
            self.low, self.width, self.first = 0, 510, True


@lru_cache(maxsize=20)
def template(kind, rows, skipped=0):
    coder = Cabac(kind)
    emit = coder.bin
    offsets, bits = [], []
    previous = 0

    def skip(x):
        return (skipped >> (x // (COLUMNS // LANES))) & 1

    for mb in range(rows * COLUMNS):
        y, x = divmod(mb, COLUMNS)
        seed = y == 0 and x % (COLUMNS // LANES) == 0
        neighbors = int(x > 0 and not skip(x - 1)) + int(y > 0 and not skip(x))
        if skip(x):
            emit((11 if kind == "P" else 24) + neighbors, 1)
            coder.terminate(mb == rows * COLUMNS - 1)
            position = len(coder.out) * 8 + coder.used + coder.pending
            bits.append(position - previous)
            previous = position
            continue
        if kind == "I":
            emit(3 + neighbors, 1)
            contexts = (6, 7, 9, 10)
        elif kind == "P":
            emit(11 + neighbors, 0)
            emit(14, 1)
            emit(17, 1)
            contexts = (18, 19, 20, 20)
        else:
            emit(24 + neighbors, 0)
            emit(27 + neighbors, 1)
            emit(30, 1)
            emit(31, 1)
            for bit in (1, 0, 1, 1):
                emit(32, bit)
            contexts = (33, 34, 35, 35)
        coder.terminate(seed)
        if seed:
            offsets.append((len(coder.out), x // (COLUMNS // LANES)))
            coder.out.extend(b"\x80" * 384)
        else:
            left = not x or (not y and (x - 1) % (COLUMNS // LANES) == 0 and not skip(x - 1))
            above = not y or (y == 1 and x % (COLUMNS // LANES) == 0)
            for ctx, bit in zip(contexts, (0, 0, 0, int(not y))):
                emit(ctx, bit)
            # Skipped neighbours have no chroma mode, but unlike an
            # unavailable block they count as zero for luma DC.
            emit(66 - left - above - int(x > 0 and skip(x - 1)), 1)
            emit(67, int(y != 0))
            if y:
                emit(67, 0)
            emit(60, 0)
            emit(85 + left + 2 * above, 0)
        coder.terminate(mb == rows * COLUMNS - 1)
        position = len(coder.out) * 8 + coder.used + coder.pending
        bits.append(position - previous)
        previous = position
    # Convert RBSP to EBSP, charging each prevention byte to its block.
    escaped = bytearray()
    seeds = []
    count = zeroes = 0
    by_offset = dict(offsets)
    for i, length in enumerate(bits):
        end = count + length
        for pos in range(count // 8, end // 8):
            byte = coder.out[pos]
            if zeroes == 2 and byte <= 3:
                escaped.append(3)
                bits[i] += 8
                zeroes = 0
            if pos in by_offset:
                seeds.append((len(escaped), by_offset[pos]))
            escaped.append(byte)
            zeroes = zeroes + 1 if not byte else 0
        count = end
    return bytes(escaped), seeds, tuple(bits)


def bars_picture(kind, number, poc, idr, ram, y, uv, skipped=0):
    if kind not in ("I", "P", "B") or (idr and kind != "I"):
        raise ValueError("Invalid bar slice type")
    if not 0 <= skipped < 1 << LANES or (kind != "P" and skipped):
        raise ValueError("Invalid skip mask")
    seeds = []
    for x in range(0, WIDTH, WIDTH // LANES):
        seeds.append(bytes([ram[y + x]]) * 256 + bytes([ram[uv + x]]) * 64 +
                     bytes([ram[uv + x + 1]]) * 64)
    if any(min(seed) < 4 for seed in seeds):
        raise ValueError("Unsafe sample for CABAC template")
    parts, counts = [], []
    for start, end in zip(CUTS, CUTS[1:]):
        first = start * COLUMNS
        if idr:
            header = b"\x65" + idr_header(first, 3, 5, 11)
        elif kind == "I":
            header = b"\x41" + aligned(ue(first) + ue(7) + ue(3) +
                       f"{number & 15:04b}{poc & 31:05b}" + "0" + ue(22) + ue(1))
        else:
            header = inter_header(first, kind, number, poc)
        raw, positions, sizes = template(kind, end - start, skipped)
        data = bytearray(raw)
        for offset, lane in positions:
            data[offset:offset + 384] = seeds[lane]
        nal = header + data
        parts.append(struct.pack(">I", len(nal)) + nal)
        counts.extend(sizes)
        counts[first] += 8 * (4 + len(header))
    return Picture(tuple(parts), tuple(counts))

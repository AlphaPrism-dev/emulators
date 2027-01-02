#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Opt-in AVC accelerator for the 4.01 PAL UHD pipeline."""

from dataclasses import dataclass
import hashlib
import re
import struct
import subprocess

from a7r2_beaune_video import BlockProbe, WIDTH, HEIGHT, RAM_BASE, UHD_GRID

COLUMNS = UHD_GRID.columns
ROWS = UHD_GRID.rows
BLOCKS = COLUMNS * ROWS
# The worker puts seven boundaries on its stack before the 0x901 loop.
CUTS = (0, 16, 33, 50, 67, 84, 101, 118, ROWS)
START = b"\0\0\0\1"
DMA = 0x5C018280
VIDEO_BUS = 0x50E10000
INFO_BUS = 0x43EF96F0
VIDEO_BYTES = 32 << 20
INFO_BYTES = 512 * 32


def ring_parts(base, capacity, cursor, blocks):
    """Split source blocks at the destination ring boundary, in order."""
    if not base <= cursor < base + capacity:
        raise ValueError("Invalid ring cursor")
    parts = []
    total = 0
    for source, length in blocks:
        total += length
        if length <= 0 or total >= capacity:
            raise ValueError("Invalid ring transfer length")
        while length:
            size = min(length, base + capacity - cursor)
            parts.append((source, cursor, size))
            source += size
            length -= size
            cursor = base + (cursor + size - base) % capacity
    return parts, cursor

# Intra scaling lists in raster order, measured from the PPS generated
# by the 4.01 controller for this profile. Check the actual PPS at DMA.
SCALING = ("cqm4iy=12,16,18,24,16,16,28,30,18,28,30,36,24,30,36,28:"
           "cqm4ic=10,16,24,32,16,24,32,40,24,32,40,48,32,40,48,64:"
           "cqm8i=12,14,16,17,18,21,24,31,14,15,16,20,23,25,27,35,"
           "16,16,17,22,28,29,30,39,17,20,22,26,28,31,33,43,"
           "18,23,28,28,30,33,36,46,21,25,29,31,33,33,32,41,"
           "24,27,30,33,36,32,28,36,31,35,39,43,46,41,36,41")
PPS_SHA256 = "ec8373ae6d057ce49ef259b90b6a04774d94f6ab36022a1e28f3a85a456e33fe"


def idr_header(first, pps, poc_bits, qp_drop):
    def ue(n):
        code = bin(n + 1)[2:]
        return code.rjust(2 * len(code) - 1, "0")

    # I slice, frame_num = idr_pic_id = POC = 0. Both reference marking
    # flags are clear. Negative slice_qp_delta, deblocking disabled.
    bits = (ue(first) + ue(7) + ue(pps) + "0000" + ue(0) + "0" * poc_bits
            + "00" + ue(2 * qp_drop) + ue(1))
    size = (len(bits) + 7) // 8
    return int(bits.ljust(size * 8, "1"), 2).to_bytes(size, "big")


def adapt_slice(nal, first, destination):
    # Preserve the CABAC payload and QP 15. x264 uses PPS 0, six POC bits
    # and initial QP 18. This Sony PPS uses ID 3, five bits and QP 26.
    original = idr_header(first, 0, 6, 3)
    if not nal.startswith(b"\x65" + original) or len(nal) <= len(original) + 1:
        raise ValueError("Unsupported x264 IDR header")
    return nal[:1] + idr_header(destination, 3, 5, 11) + nal[1 + len(original):]


def unpack_nals(data):
    pos = 0
    while pos < len(data):
        size = int.from_bytes(data[pos:pos + 4], "big")
        pos += 4
        if not size or pos + size > len(data):
            raise ValueError("Bad length-prefixed AVC payload")
        yield data[pos:pos + size]
        pos += size


def transfer_frames(tag, address, data):
    for off in range(0, len(data), 56):
        block = data[off:off + 56]
        yield b"VDMA" + tag + struct.pack("<II", address + off, len(block)) + block.ljust(56, b"\0")


def first_block(nal):
    # first_mb_in_slice is the first unsigned Exp-Golomb field. Its
    # longest valid encoding for this geometry fits in 29 bits.
    head = int.from_bytes(nal[1:5], "big")
    width = 33 - head.bit_length()
    if len(nal) < 5 or width > 15:
        raise ValueError("Invalid UHD slice header")
    return (head >> (33 - 2 * width)) - 1


@dataclass(frozen=True)
class Picture:
    parts: tuple[bytes, ...]
    block_bits: tuple[int, ...] = ()

    @staticmethod
    def slices(stream, count, step):
        prefix, *units = re.split(rb"\x00\x00\x00?\x01", stream)
        if prefix or not all(units) or len(units) < count + 2:
            raise ValueError("Incomplete Annex B access unit")
        headers, slices = units[:-count], units[-count:]
        if [n[0] & 31 for n in headers] not in ([7, 8], [7, 8, 6]):
            raise ValueError("Expected SPS, PPS and optional SEI")
        for i, nal in enumerate(slices):
            if nal[0] != 0x65 or first_block(nal) != i * COLUMNS * step:
                raise ValueError("Unexpected IDR slice geometry")
        return slices

    @classmethod
    def encode(cls, ram, y, uv):
        size = WIDTH * HEIGHT
        luma = bytes(ram[y:y + size])
        chroma = bytes(ram[uv:uv + size // 2])
        if len(luma) != size or len(chroma) != size // 2:
            raise ValueError("Short VDI planes")

        def encode_grid(step, pad):
            raw = luma[:WIDTH * pad] + luma + chroma[:WIDTH * pad // 2] + chroma
            stream = subprocess.check_output([
                "ffmpeg", "-nostdin", "-v", "error", "-f", "rawvideo",
                "-s", f"{WIDTH}x{HEIGHT + pad}", "-pix_fmt", "nv12", "-framerate", "25",
                "-i", "pipe:0", "-pix_fmt", "yuv420p", "-frames:v", "1",
                "-threads", "1", "-c:v", "libx264", "-preset", "veryfast", "-qp", "18",
                "-x264-params", f"slice-max-mbs={COLUMNS * step}:{SCALING}", "-f", "h264", "pipe:1",
            ], input=raw, timeout=30)
            return cls.slices(stream, (ROWS + pad // 16 + step - 1) // step, step)

        # The guest patches exactly eight NAL lengths. x264 uses a uniform
        # grid, but the first guest slice is one MB row shorter. Take the
        # first 16 rows from grid A. Shift grid B down by one MB row and
        # discard its entire first slice. IDR slices predict independently.
        first = encode_grid(16, 0)[0]
        rest = encode_grid(17, 16)[1:]
        parts = []
        for i, nal in enumerate([first, *rest]):
            adapted = adapt_slice(nal, i * 17 * COLUMNS, CUTS[i] * COLUMNS)
            parts.append(struct.pack(">I", len(adapted)) + adapted)
        return cls(tuple(parts))

    def bits(self, index):
        if self.block_bits:
            return self.block_bits[index]
        part = (index // COLUMNS + 1) // 17
        blocks = (CUTS[part + 1] - CUTS[part]) * COLUMNS
        position = index - CUTS[part] * COLUMNS
        total = len(self.parts[part]) * 8
        # The hardware's per-block distribution is unknown. Conserve
        # every measured bit, including remainders, within its slice.
        return total * (position + 1) // blocks - total * position // blocks


def ue(v):
    digits = bin(v + 1)[2:]
    return digits.rjust(len(digits) * 2 - 1, "0")


def aligned(bits):
    n = (len(bits) + 7) // 8
    return int(bits.ljust(n * 8, "1"), 2).to_bytes(n, "big")


def skip_payloads(rows):
    # A constant source gives libx264 an all-skip CABAC slice. Its skip
    # flags and end_of_slice bins depend on block count, type and QP.
    stream = subprocess.check_output([
        "ffmpeg", "-nostdin", "-v", "error", "-f", "lavfi", "-i",
        f"color=c=gray:s={WIDTH}x{rows * 16}:r=25", "-frames:v", "4",
        "-c:v", "libx264", "-threads", "1", "-preset", "veryfast", "-qp", "18",
        "-x264-params", "bframes=2:b-adapt=0:b-pyramid=none:weightp=0:weightb=0:ref=1:direct=spatial",
        "-f", "h264", "pipe:1"], timeout=30)
    units = re.split(rb"\x00\x00\x00?\x01", stream)[1:]
    if [n[0] & 31 for n in units] != [7, 8, 6, 5, 1, 1, 1]:
        raise ValueError("Unexpected x264 skip sequence")
    p, b = units[4:6]
    if not p.startswith(bytes.fromhex("419a261f")) or not b.startswith(bytes.fromhex("019e42893f")):
        raise ValueError("Unexpected x264 skip headers")
    return {"P": p[4:], "B": b[5:]}


def inter_header(first, kind, number, poc, pps=3):
    # CABAC init 0, default reference indices and lists, sliding window.
    # B uses spatial direct, QP 20. P uses QP 18. Disable deblocking.
    b = kind == "B"
    tail = (ue(6 if b else 5) + ue(pps) + f"{number & 15:04b}{poc & 31:05b}"
            + ("1000" if b else "000") + "1" + ue(12 if b else 16) + ue(1))
    return bytes([1 if b else 0x41]) + aligned(ue(first) + tail)


def inter_picture(payloads, kind, number, poc, pps=3):
    parts = []
    for start, end in zip(CUTS, CUTS[1:]):
        nal = inter_header(start * COLUMNS, kind, number, poc, pps) + payloads[end - start][kind]
        parts.append(struct.pack(">I", len(nal)) + nal)
    return Picture(tuple(parts))


def intra_picture(source, number, poc):
    # The input is immutable. Reuse independent I-slice CABAC data with a
    # non-IDR header and the still-active 4.01 PPS 3.
    parts = []
    for row, part in zip(CUTS, source.parts):
        first = row * COLUMNS
        payload = part[5 + len(idr_header(first, 3, 5, 11)):]
        bits = (ue(first) + ue(7) + ue(3) + f"{number & 15:04b}{poc & 31:05b}"
                + "0" + ue(22) + ue(1))
        nal = b"\x41" + aligned(bits) + payload
        parts.append(struct.pack(">I", len(nal)) + nal)
    return Picture(tuple(parts))


# Five slots per lane. The second lane of slot 4 follows the first in
# the upper region. 0x602 changes on reuse, even for identical input.
FIFO_SLOTS = tuple((0x4C75800 + i * 0x204E00,
                    0x37C8000 + i * 0x204E00 if i != 4 else 0x568DE00)
                   for i in range(5))
FENCES = (0x047FFFC0, 0x047FFFE0, 0x07FFFFC0, 0x07FFFFE0)
DMA_STATUS = 0x5C018028
DMA_CLEAR = 0x5C018038


def cod_weights(row_costs):
    """Mirror MBP0's per-slice reduction and its zero-weight rule."""
    if len(row_costs) != ROWS:
        raise ValueError("Incomplete COD rows")
    return tuple(max(1, sum(row_costs[a:b])) for a, b in zip(CUTS, CUTS[1:]))


def check_cod(core, job, row_costs):
    # AlphaPrism E3600027 identified separate weights and sum_isatd.
    # These offsets and the >> 2 before accumulation are specific to 4.01.
    weights = cod_weights(row_costs)
    actual = struct.unpack(">8I", core.cpu.mem_read(job + 0xAB8, 32))
    if actual != weights or core.word(job + 0xA78) != sum(weights):
        raise ValueError(f"Invalid COD weights or sum_isatd: {actual}, expected {weights}")
    return weights


def check_cbe(core, job, parts):
    """Cross-check the two guest accounting slots before the BSIO handoff."""
    if len(parts) != 8:
        raise ValueError("Expected eight CBE partitions")
    lengths = []
    for bank in range(2):
        # Same stride and final field as IMOLA, different record base.
        slot = job + 0xB80 + 0x5C * bank
        counts = struct.unpack(">4I", core.cpu.mem_read(slot + 0x24, 16))
        group = parts[bank * 4:bank * 4 + 4]
        if counts != tuple(8 * len(part) for part in group):
            raise ValueError(f"CBE partition bit count mismatch in bank {bank}")
        payload = sum(len(part) - 4 for part in group)
        total = payload + 4 * len(group)
        # 4.01 length-prefixed mode includes the four NAL sizes in both
        # +0x54 and +0x58. +0x4c excludes them. Sample only after 0x30.
        if (core.word(slot + 0x4C) != payload or
                any(core.word(addr) != total for addr in
                    (slot + 0x54, slot + 0x58, job + 0xAD8 + bank * 4, job + 0xAE0 + bank * 4))):
            raise ValueError(f"CBE length mismatch in bank {bank}")
        lengths.append(total)
    if core.word(job + 0xA9C) != sum(lengths) or core.word(job + 0xAAC) != sum(lengths) - 32:
        raise ValueError("CBE aggregate length mismatch")
    return tuple(lengths)


class AvcProbe(BlockProbe):
    """Hold the current picture until the ARM peer commits both writes."""

    def __init__(self, video, output):
        super().__init__(video)
        self.output = output
        self.count = 0
        self.motion_pictures = 0
        self.skipped_blocks = 0
        self.gop = 12
        self.last_anchor = None
        self.inter_encoder = None
        self.video_addr, self.info_addr = VIDEO_BUS, INFO_BUS
        self.payloads = None
        self.reference = None
        self.parameter_sets = b""
        self.period = b""
        self.transfers = ()
        self.reset_job()

    def reset_job(self):
        self.samples.clear()
        self.left = None
        self.motion = None
        self.row_costs = [0] * ROWS
        self.weights = None
        self.parts_seen = 0
        self.picture = None
        self.analyzed = self.consumed = 0
        self.pending = 0
        self.job = None
        self.finished = False
        self.replies = []
        self.lengths = None
        self.expected_ack = None

    def begin(self, core):
        if (core.last_request != struct.pack(">II", 0x20, 0x8035FB40)
                or core.local.get(0x901) != UHD_GRID.blocks
                or core.local.get(0x93F) != 1 or not self.video.last_planes):
            raise ValueError("Unexpected AVC job")
        y, uv = (RAM_BASE + core.local[k] * 8 for k in (0x910, 0x912))
        frame, scene = self.video.captured.get((y, uv), (None, None))
        ram = core.cpu.beaune_ram
        if (scene is None or ram[y:y + len(scene.luma)] != scene.luma
                or ram[uv:uv + len(scene.chroma)] != scene.chroma):
            raise ValueError("AVC source does not match VDI")
        sp = core.read(core.reg.UC_MIPS_REG_SP) & 0x1FFFFFFF
        cuts = struct.unpack(">7I", core.cpu.mem_read(sp + 0x20, 28))
        if cuts != tuple(row * COLUMNS for row in CUTS[1:-1]):
            raise ValueError("Unexpected AVC part geometry")
        self.job = 0x35FB40
        self.y = y
        # Like IMOLA, the first two B pictures precede the IDR in display
        # order. PAL uses 12-picture groups and a 24-picture IDR period.
        # Check this prediction against the controller's AUD at transfer.
        q = self.count % (2 * self.gop)
        number = 1 + (q - 1) // 3
        self.poc = q if q % 3 == 0 else q - 3
        self.kind = "I" if q % self.gop == 0 else "B" if q % 3 else "P"
        if self.kind != "I":
            self.motion = self.video.costs_for(frame)
        if self.video.dynamic:
            from a7r2_beaune_bars import MovingBars, bars_picture
            # A stop between anchors can leave one or two pictures. The
            # worker selects the last queued image for the final reference.
            if (self.video.stopping and self.kind == "P"
                    and frame in (self.count, self.count + 1)):
                self.poc = q + frame - self.count - 2
            if frame != self.count - q + self.poc + 2:
                raise ValueError(f"Unexpected VDI frame {frame} for AVC job {self.count}")
            if not isinstance(self.video.scene, MovingBars):
                from a7r2_beaune_inter import InterEncoder
                if self.inter_encoder is None:
                    self.inter_encoder = InterEncoder(self.gop)
                self.picture = self.inter_encoder.picture(
                    self.video, frame, scene, self.kind, number, self.poc, not q)
            else:
                mask = self.skip_columns(scene) if self.video.scene.inter else 0
                self.picture = bars_picture(self.kind, number, self.poc, not q, ram, y, uv, mask)
        elif not q:
            if self.reference is None:
                self.reference = Picture.encode(ram, y, uv)
            self.picture = self.reference
        elif self.kind == "I":
            self.picture = intra_picture(self.reference, number, self.poc)
        else:
            if self.payloads is None:
                self.payloads = {r: skip_payloads(r) for r in (16, 17)}
            self.picture = inter_picture(self.payloads, self.kind, number, self.poc)
        if core.native:
            core.native.prepare(core, self, y)

    def skip_columns(self, scene):
        from a7r2_beaune_bars import LANES
        # Constant columns make zero-vector prediction unambiguous.
        # Preserve intra coding for changes and reordered B jobs.
        columns = [(scene.luma[x], scene.chroma[x:x + 2])
                   for x in range(0, WIDTH, WIDTH // LANES)]
        mask = 0
        if self.kind == "P" and self.last_anchor:
            mask = sum(1 << i for i, value in enumerate(columns) if value == self.last_anchor[i])
        if self.kind != "B":
            self.last_anchor = columns
        self.skipped_blocks += mask.bit_count() * BLOCKS // LANES
        return mask

    def ready(self, core, pc, key):
        if self.finished or self.results:
            return False
        if key == 0x901 and pc == (0x80018CB8 if self.analyzed < 4 else 0x8001908C):
            if self.analyzed >= BLOCKS or self.cost is not None:
                return False
            if not self.picture:
                self.begin(core)
            self.measure(core.cpu.beaune_ram, self.y, self.analyzed)
            self.analyzed += 1
            return True
        if key == 0x3D0 and pc == (0x80018F98 if self.analyzed < BLOCKS else 0x80019434):
            if (self.cost is not None or self.consumed >= self.analyzed
                    or self.analyzed != min(self.consumed + 4, BLOCKS)):
                return False
            self.results = {0x3D1: self.picture.bits(self.consumed)}
            self.consumed += 1
            return True
        return super().ready(core, pc, key)

    def drained(self, core):
        if self.consumed != BLOCKS or self.results or self.cost is not None:
            return False
        # The actual MBP loop has stored its accumulated count here.
        if core.word(self.job + 0xA7C) != 8 * sum(map(len, self.picture.parts)):
            raise ValueError("MBP bit accumulator disagrees with the coded picture")
        return True

    def store(self, core):
        # Validate the physical slot pair before changing either lane.
        self.banks = []
        self.segments = []
        for i, start in enumerate(FIFO_SLOTS[self.count % 5]):
            fifo = core.fifos[i]
            if (fifo.get(0x601) != start or fifo.get(0x605) != 1 or
                    not 0 < fifo.get(0x602, 0) <= 0x204E00 or fifo[0x602] % 512):
                raise ValueError("Unsupported AVC output FIFO")
            payload = b"".join(self.picture.parts[i * 4:i * 4 + 4])
            # 0x602 is the aligned producer offset. The slot size itself
            # denotes the start of an unused slot. Each lane wraps
            # independently, before the corresponding ARM DMA transfer.
            offset = fifo[0x602] % 0x204E00
            base = RAM_BASE + start
            if not 0 < len(payload) <= 0x204E00 or base + 0x204E00 > len(core.cpu.beaune_ram):
                raise ValueError("AVC picture exceeds the output FIFO")
            first = min(len(payload), 0x204E00 - offset)
            self.banks.append((base + offset, payload))
            self.segments.append((base + offset, payload[:first]))
            if first < len(payload):
                self.segments.append((base, payload[first:]))
        for addr, payload in self.segments:
            core.cpu.beaune_ram[addr:addr + len(payload)] = payload

    def count_part(self, core, bank, part):
        # At 0x8fd30854 the guest passes bank, last flag and part index.
        # At 0x8fd309c0 it rounds its own header contribution up to bytes.
        if (bank, part) != (self.parts_seen % 2, self.parts_seen // 2) or self.parts_seen >= 8:
            raise ValueError("Out-of-order CBE partition interrupt")
        slot = self.job + 0xB80 + 0x5C * bank
        header = core.word(slot + 0x24 + part * 4)
        bits = 8 * len(self.picture.parts[4 * bank + part])
        if not 0 < header < bits - 7 or self.results:
            raise ValueError("Invalid AVC header budget or stale result")
        # 0x3d7 is modeled empty. The guest discards the 0x3dc read.
        self.results = {0x3D9: 1, 0x3DB: 1, 0x3D7: 0, 0x3DA: bits - ((header + 7) & ~7),
                        0x3DC: 0}
        self.parts_seen += 1

    def finish(self, core):
        if self.parts_seen != 8 or self.results or self.pending or self.weights is None:
            raise ValueError("Incomplete COD or CBE handoff")
        self.lengths = check_cbe(core, self.job, self.picture.parts)
        if self.lengths != tuple(len(payload) for _, payload in self.banks):
            raise ValueError("MBP lengths disagree with the two VCL banks")
        data = b"".join(bytes(core.cpu.beaune_ram[addr:addr + len(part)])
                        for addr, part in self.segments)
        if data != b"".join(self.picture.parts):
            raise ValueError("AVC buffer readback mismatch")
        self.finished = True

    def collect(self, controller):
        # The 0x40 reply programs a direct transfer and a little-endian list.
        ram = controller.cpu.beaune_ram
        first = struct.unpack(">16I", controller.cpu.mem_read(DMA + 4, 64))
        if (controller.word(DMA + 0x44) != 1 or first[5] != self.video_addr or
                (first[2], first[7], first[8], first[10]) != (0x731, 0x731, 1, 1) or
                first[0] != 0x5E40C0 or not 0 < first[11] <= 4096):
            raise ValueError("Unsupported AVC DMA")
        header_size = first[11]
        if self.video_addr + header_size == VIDEO_BUS + VIDEO_BYTES and first[12] == 0x626900:
            second = struct.unpack_from("<16I", ram, first[12])
            if second[0] == first[0] + header_size:
                header_size += second[11]
                if header_size > 4096:
                    raise ValueError("Oversized AVC header")
        header = bytes(ram[first[0]:first[0] + header_size])
        nals = tuple(unpack_nals(header))
        types = [n[0] & 31 for n in nals]
        prefix = types.index(9) if 9 in types else -1
        if (prefix < 0 or types[:prefix] not in ([], [8], [7, 8])
                or not types[prefix + 1:] or any(t != 6 for t in types[prefix + 1:])
                or nals[prefix] != bytes([9, {"I": 16, "P": 48, "B": 80}[self.kind]])
                or (not self.count and prefix != 2)
                or (prefix == 2 and hashlib.sha256(nals[1]).hexdigest() != PPS_SHA256)):
            raise ValueError(f"Unsupported firmware AVC parameter sets or NAL types {types}")
        blocks = [(first[0], header_size)] + [(addr, len(part)) for addr, part in self.segments]
        slices, end = ring_parts(VIDEO_BUS, VIDEO_BYTES, self.video_addr, blocks)
        records, index = ring_parts(INFO_BUS, INFO_BYTES, self.info_addr,
                                    [(0x65D8C0, 64 if prefix else 32)])
        entry = first
        chunks = []
        for i, (src, dest, size) in enumerate(slices + records):
            link = 0x626900 + 64 * i
            if entry[:13] != (src, 0, 0x731, 0, 0, dest, 0, 0x731, 1, 0, 1, size, link):
                raise ValueError(f"Wrong AVC bank or DMA descriptor {i} at picture {self.count}")
            chunks.append((dest, bytes(ram[src:src + size])))
            entry = struct.unpack_from("<16I", ram, link)
        self.fence = link
        self.check_fences(ram, link, self.fence)
        video = b"".join(part for _, part in chunks[:len(slices)])
        info = b"".join(part for _, part in chunks[len(slices):])
        if sum(struct.unpack_from(">I", info, i)[0] for i in range(0, len(info), 32)) != len(video):
            raise ValueError("Invalid AVC lengths")
        if video[len(header):] != b"".join(self.picture.parts):
            raise ValueError("Firmware slice sizes disagree with the encoded NAL units")
        annex = b"".join(START + n for n in unpack_nals(video))
        # The controller sends SPS 0 and PPS 3 only at the start. Restore
        # this decoder state for each fresh verification process. Do not
        # change the stream sent to the ARM guest or the Annex B export.
        if not self.count:
            self.parameter_sets = START + nals[0] + START + nals[1]
        if self.count and self.count % (2 * self.gop) == 0:
            self.period = self.parameter_sets
        period = self.period + annex
        if not self.video.dynamic:
            subprocess.run(["ffmpeg", "-nostdin", "-v", "error", "-xerror", "-err_detect", "explode",
                            "-f", "h264", "-i", "pipe:0", "-f", "null", "-"],
                           input=period, check=True, timeout=30)
        with self.output.open("ab" if self.count else "xb") as stream:
            stream.write(annex)
        self.period = b"" if self.video.dynamic else period
        # Keep the peer's contiguous packet grouping independent of how
        # the source FIFO banks split at their respective wrap points.
        self.transfers = tuple(
            (addr, payload[off:off + n])
            for base, capacity, cursor, payload in (
                (VIDEO_BUS, VIDEO_BYTES, self.video_addr, video),
                (INFO_BUS, INFO_BYTES, self.info_addr, info))
            for off, addr, n in ring_parts(base, capacity, cursor, [(0, len(payload))])[0])
        self.expected_ack = struct.pack("<II", end, index)
        print(f"AVC {self.count} {self.kind} POC {self.poc}, VCL banks {self.lengths}, "
              f"{len(annex)} Annex B bytes in {self.output}", flush=True)

    @staticmethod
    def check_fences(ram, link, start=0x6269C0):
        for i, dest in enumerate(FENCES):
            if link != start + 64 * i:
                raise ValueError("Unexpected AVC fence link")
            entry = struct.unpack_from("<16I", ram, link)
            if entry[:12] != (0x1FC06380, 0, 0x730, 0, 0, dest, 0, 0x731, 0, 0, 1, 4):
                raise ValueError("Unexpected AVC fence")
            link = entry[12]
        if link:
            raise ValueError("Unterminated AVC fence chain")

    def acknowledge(self, controller, ack):
        if not self.finished or not self.expected_ack or ack != self.expected_ack:
            raise ValueError("Unexpected video DMA acknowledgement")
        self.complete_dma(controller, self.fence)
        if self.motion is not None:
            self.motion_pictures += 1
        self.video_addr, self.info_addr = struct.unpack("<II", ack)
        self.transfers = ()
        self.count += 1
        self.reset_job()

    @staticmethod
    def complete_dma(controller, start):
        if not controller.word(DMA_STATUS - 8) & 1 or controller.word(DMA_STATUS):
            raise ValueError("Masked or overlapping DMA completion")
        AvcProbe.check_fences(controller.cpu.beaune_ram, start, start)
        for dest in FENCES:
            controller.put(dest, controller.word(0x1FC06380))
        controller.put(DMA + 0x44, 0)
        controller.put(DMA_STATUS + 8, 0)
        controller.put(DMA_STATUS, 1)
        controller.interrupt(0x100, 0x800, DMA_CLEAR)

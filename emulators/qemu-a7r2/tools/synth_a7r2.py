#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# FAT writer and NAND construction adapted from André Domingues,
# AlphaPrism-dev/emulators c73a6d0, emulators/a6000/tools/mknand_synth.py.
# The original synthetic NAND script was contributed separately from a6000-qemu.
"""Build the ILCE-7RM2 4.01 logical flash from a locally unpacked updater."""
from __future__ import annotations

from pathlib import Path
import re
import struct
import sys

NAND_SIZE = 0x1e300000
TABLE_MAGIC = b"82461.00"


class Fat:
    """Add files to a freshly formatted FAT12/16 volume (long names kept)."""

    def __init__(self, image: bytearray):
        self.image = image
        bps, spc, reserved, fats, roots, total16 = struct.unpack_from("<HBHBHH", image, 11)
        fat_sectors = struct.unpack_from("<H", image, 22)[0]
        total = total16 or struct.unpack_from("<I", image, 32)[0]
        self.cluster = bps * spc
        self.fat_offsets = [(reserved + i * fat_sectors) * bps for i in range(fats)]
        root = (reserved + fats * fat_sectors) * bps
        self.root = [(root, roots * 32)]
        self.data = root + roots * 32
        self.bits = 12 if (total - self.data // bps) // spc < 4085 else 16
        self.next = 2
        self.serial = 0

    def _link(self, cluster: int, value: int) -> None:
        for base in self.fat_offsets:
            if self.bits == 16:
                struct.pack_into("<H", self.image, base + 2 * cluster, value & 0xFFFF)
                continue
            at = base + cluster * 3 // 2
            old = struct.unpack_from("<H", self.image, at)[0]
            new = (old & 0x000F) | (value & 0xFFF) << 4 if cluster & 1 \
                else (old & 0xF000) | (value & 0xFFF)
            struct.pack_into("<H", self.image, at, new)

    def _allocate(self, data: bytes) -> int:
        count = max(1, -(-len(data) // self.cluster))
        first = self.next
        self.next += count
        start = self.data + (first - 2) * self.cluster
        if start + count * self.cluster > len(self.image):
            raise ValueError("partition full")
        self.image[start:start + len(data)] = data
        for cluster in range(first, first + count):
            self._link(cluster, 0xFFFF if cluster == first + count - 1 else cluster + 1)
        return first

    def _slot(self, directory: list[tuple[int, int]], count: int) -> int:
        for offset, size in directory:
            run = 0
            for at in range(offset, offset + size, 32):
                run = run + 1 if self.image[at] == 0 else 0
                if run == count:
                    return at - 32 * (count - 1)
        raise ValueError("directory full")

    def _entry(self, directory, name: str, attribute: int, cluster: int, size: int) -> None:
        self.serial += 1
        short = f"F{self.serial:05d}~1BIN".encode()
        checksum = 0
        for byte in short:
            checksum = (((checksum & 1) << 7) + (checksum >> 1) + byte) & 0xFF
        units = name.encode("utf-16-le")
        if len(units) % 26:
            units += b"\0\0"
        units += b"\xff" * (-len(units) % 26)
        pieces = [units[i:i + 26] for i in range(0, len(units), 26)]
        at = self._slot(directory, len(pieces) + 1)
        for order in range(len(pieces), 0, -1):
            piece = pieces[order - 1]
            flag = order | (0x40 if order == len(pieces) else 0)
            self.image[at:at + 32] = (bytes([flag]) + piece[:10] + bytes([0x0F, 0, checksum])
                                      + piece[10:22] + b"\0\0" + piece[22:])
            at += 32
        self.image[at:at + 32] = struct.pack("<11sB10xHHHI", short, attribute,
                                             0, 0x21, cluster, size)

    def add_file(self, name: str, data: bytes, directory=None) -> None:
        cluster = self._allocate(data) if data else 0
        self._entry(directory or self.root, name, 0x20, cluster, len(data))

    def add_dir(self, name: str) -> list[tuple[int, int]]:
        cluster = self._allocate(bytes(self.cluster))
        start = self.data + (cluster - 2) * self.cluster
        for slot, (dots, target) in enumerate(((b".", cluster), (b"..", 0))):
            self.image[start + 32 * slot:start + 32 * slot + 32] = struct.pack(
                "<11sB10xHHHI", dots.ljust(11), 0x10, 0, 0x21, target, 0)
        self._entry(self.root, name, 0x10, cluster, 0)
        return [(start, self.cluster)]


def blank_fat(size: int) -> Fat:
    """Format a deterministic FAT12/16 volume, 16 KiB clusters, two FATs."""
    total, remainder = divmod(size, 512)
    if remainder or not 2048 <= total <= 0x40000:
        raise ValueError("unsupported FAT volume size")
    spc, roots = 32, 512
    sectors = 1
    while True:
        count = (total - 1 - 2 * sectors - roots // 16) // spc
        bits = 12 if count < 4085 else 16
        required = ((count + 2) * bits + 4095) // 4096
        if required <= sectors:
            break
        sectors = required
    image = bytearray(size)
    image[:11] = b"\xeb\x3c\x90MSDOS5.0"
    struct.pack_into("<HBHBHHBHHHII", image, 11, 512, spc, 1, 2, roots,
                     total if total < 65536 else 0, 0xf8, sectors, 63, 255, 0,
                     total if total >= 65536 else 0)
    struct.pack_into("<BBBI11s8s", image, 36, 0x80, 0, 0x29, 0x7a200401,
                     b"NO NAME    ", f"FAT{bits}   ".encode())
    image[510:512] = b"\x55\xaa"
    fat = Fat(image)
    for base in fat.fat_offsets:
        image[base:base + bits // 4] = b"\xf8" + b"\xff" * (bits // 4 - 1)
    return fat


def partitions(tree: Path):
    lines = (tree / "0300_partconf/partinf.conf").read_text(encoding="latin1")
    rows = []
    end = 512
    for line in lines.splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        start, size, kind, flags = (int(x, 0) for x in line.split(","))
        if size:
            if (start < end or start + size > NAND_SIZE or start % 512 or size % 512):
                raise ValueError("overlapping or invalid logical partition")
            end = start + size
        rows.append((start, size, kind, flags))
    if len(rows) != 30 or end != 0x1b6c0000 or rows[1][:2] != (0x640000, 0xd00000):
        raise ValueError("unexpected ILCE-7RM2 partition layout")
    devices = [i for i, (_, size, kind, _) in enumerate(rows, 1) if size and kind in (2, 3)]
    if devices != [3, 5, 7, 15, 16]:
        raise ValueError("unexpected ILCE-7RM2 device partitions")
    return rows


def table_sector(rows):
    data = bytearray(512)
    struct.pack_into("<8sI", data, 0, TABLE_MAGIC, len(rows))
    for i, row in enumerate(rows):
        struct.pack_into("<4I", data, 32 + i * 16, *row)
    return data


def log_blocks(data: bytes):
    for marker in re.finditer(b"LGNM", data):
        pos = start = marker.start() - 4
        while 0 <= pos <= len(data) - 4:
            size, = struct.unpack_from("<I", data, pos)
            if not size and pos > start:
                yield data[start:pos]
            if not 8 <= size <= 4096:
                break
            pos += size


def log_config(sections):
    blocks = [block for section in sections for block in log_blocks(section)]
    if len(blocks) != 1 or len(blocks[0]) != 3372:
        raise ValueError("expected one 4.01 log configuration in nflasha5")
    return blocks[0]


def read_ulogio(tree: Path):
    sys.path.insert(0, str(Path(__file__).resolve().parent / "fwtool.py"))
    from fwtool.sony import wbi

    with (tree / "0700_part_image/dev/nflasha5").open("rb") as stream:
        return log_config(section.contents.read() for section in wbi.readWbi(stream))


def region_backup(tree, region=None):
    root = tree / "0110_backup"
    if region is None:
        dest = (root / "MainDest.txt").read_text("latin1").split()
        if not dest:
            raise ValueError("empty MainDest.txt")
        region = dest[-1].removesuffix(".bin")
    if not re.fullmatch(r"CX7950[01]_[A-Z0-9]+", region):
        raise ValueError("invalid ILCE-7RM2 region")
    files = list(root.rglob(region + ".bin"))
    if (len(files) != 1 or not files[0].is_file() or files[0].is_symlink()
            or files[0].stat().st_size != 966053):
        raise ValueError(f"missing or invalid 4.01 factory template for {region}")
    return files[0]


def volume(tree, index, size, template):
    fat = blank_fat(size)
    app = tree / "0800_appli"
    if index == 2:
        backup = template.read_bytes()
        fat.add_file("Backup.bin", backup)
        fat.add_file("Backup.bak", backup)
        fat.add_file("ulogio.bin", read_ulogio(tree))
        # 4.01 supplies DmmConfig directly. Do not use the 3.21 WBI offsets.
        setting = app / "setting"
        if (setting / "DmmConfig.bin").stat().st_size != 84855:
            raise ValueError("unexpected DmmConfig.bin size")
        for name in ("DmmConfig.bin", "facedmy.bin", "first_ssboot", "init_bk.bak", "kemco.txt"):
            fat.add_file(name, (setting / name).read_bytes())
        for name in ("appfw_infra", "gps", "mode", "updater"):
            fat.add_dir(name)
    elif index == 10:
        fat.add_file("config.spec", (app / "tmp/config.spec").read_bytes())
        # The 4.01 font list points both Chinese fonts at /tmp/images on
        # the work partition. The Android system fonts are separate.
        images = fat.add_dir("images")
        for name in ("MYingHeiC-GB18030-SJ_wIcon.ltt",
                     "MYingHeiC-Big5-SJ_wIcon.ltt", "Sony_DI_Icons.ttf"):
            data = (app / "tmp/images" / name).read_bytes()
            if not data:
                raise ValueError(f"empty work partition asset: {name}")
            fat.add_file(name, data, images)
    elif index == 18:
        lenses = sorted(path for path in (app / "lens").glob("VX????_lensfile.bin")
                        if path.is_file() and not path.is_symlink())
        if len(lenses) != 39:
            raise ValueError("expected 39 ILCE-7RM2 4.01 lens files")
        for path in lenses:
            fat.add_file(path.name, path.read_bytes())
    return fat.image


def build(tree: Path, out: Path, region=None):
    rows = partitions(tree)
    template = region_backup(tree, region)
    with out.open("xb") as stream:
        # The logical chip extends beyond the last updater partition.
        stream.truncate(NAND_SIZE)
        stream.write(table_sector(rows))
        for number, (start, size, kind, _) in enumerate(rows, 1):
            if not size:
                continue
            if kind in (2, 3):
                data = (tree / f"0700_part_image/dev/nflasha{number}").read_bytes()
            elif number == 4:
                data = b"\xff" * size
            else:
                data = volume(tree, number, size, template)
            if not data or len(data) > size:
                raise ValueError(f"invalid nflasha{number} length")
            stream.seek(start)
            stream.write(data)
    return template.stem

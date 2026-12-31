#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Single-clip FAT32 test medium for the optional movie model.

Only creates new images. Never mount or edit the live camera's card.
The host write experiment includes flush/fsync and excludes video encoding.
"""
import hashlib
import os
from pathlib import Path
import struct
import time

from a7r2_sd import mksd

SECTOR = 512
CLUSTER = 32768
PATH = (b"PRIVATE    ", b"M4ROOT     ", b"CLIP       ", b"C0001   MP4")


def entry(name, cluster, size=0, directory=True):
    out = bytearray(32)
    out[:11] = name
    out[11] = 0x10 if directory else 0x20
    struct.pack_into("<H", out, 20, cluster >> 16)
    struct.pack_into("<HHI", out, 24, 0x21, cluster & 65535, size)
    return out


def publish(clip: Path, card: Path, sdma=False):
    size = clip.stat().st_size
    count = (size + CLUSTER - 1) // CLUSTER
    if not 0 < size <= 0xffffffff:
        raise ValueError("invalid movie size")
    layout = mksd(card)
    if count + 4 > layout["clusters"]:
        raise ValueError("movie exceeds the test card")
    data = layout["data"] * SECTOR
    fat = bytearray(layout["sf"] * SECTOR)
    struct.pack_into("<I", fat, 0, 0xffffff8)
    for k in range(1, count + 6):
        link = k + 1 if 6 <= k < count + 5 else 0xfffffff
        struct.pack_into("<I", fat, k * 4, link)
    checksum = hashlib.sha256()
    with card.open("r+b") as target:
        for j in range(2):
            target.seek((layout["nom"] + layout["rsc"] + j * layout["sf"]) * SECTOR)
            target.write(fat)
            target.seek((layout["nom"] + 1 + j * 6) * SECTOR + 488)
            target.write(struct.pack("<II", layout["clusters"] - 4 - count, 0xffffffff))
        for k, name in enumerate(PATH, 2):
            target.seek(data + (k - 2) * CLUSTER)
            if k == 2:
                target.seek(32, 1)  # volume label from mksd
            else:
                target.write(entry(b".          ", k))
                target.write(entry(b"..         ", k - 1 if k > 3 else 0))
            target.write(entry(name, k + 1, size if k == 5 else 0, k != 5))
    if sdma:
        from a7r2_sd_bench import write_movie
        return write_movie(clip, card, (data + 4 * CLUSTER) // SECTOR)
    with card.open("r+b") as target, clip.open("rb") as src:
        target.seek(data + 4 * CLUSTER)
        start = time.monotonic_ns()
        for block in iter(lambda: src.read(1024 * 1024), b""):
            checksum.update(block)
            target.write(block)
        target.flush()
        os.fsync(target.fileno())
        elapsed = (time.monotonic_ns() - start) / 1e9
    return {"bytes": size, "transport": "host", "write_seconds": elapsed,
            "host_MB_s": size / elapsed / 1e6,
            "sha256": checksum.hexdigest()}


def extract(card: Path, dest: Path, *, clip_number=1):
    """Follow the on-disk chain and check both FATs before playback."""
    if not 1 <= clip_number <= 9999:
        raise ValueError("expected a clip number from 1 to 9999")
    path = PATH[:-1] + (f"C{clip_number:04d}   MP4".encode("ascii"),)
    with card.open("rb") as src:
        def read(pos, size=SECTOR):
            src.seek(pos)
            buf = src.read(size)
            if len(buf) != size:
                raise ValueError("truncated movie card")
            return buf

        def u32(buf, offset):
            return struct.unpack_from("<I", buf, offset)[0]

        mbr = read(0)
        offset = u32(mbr, 454) * SECTOR
        boot = read(offset)
        if (mbr[510:] != b"\x55\xaa" or boot[510:] != b"\x55\xaa" or
                mbr[450] != 12 or boot[82:90] != b"FAT32   " or
                struct.unpack_from("<HB", boot, 11) != (SECTOR, 64) or boot[16] != 2):
            raise ValueError("expected an A7R II movie test card")
        length = u32(boot, 36) * SECTOR
        if not SECTOR <= length <= 2**20:
            raise ValueError("invalid FAT length")
        base = offset + struct.unpack_from("<H", boot, 14)[0] * SECTOR
        fat = read(base, length)
        if fat != read(base + length, length):
            raise ValueError("FAT copies differ")
        start = base + 2 * length
        visited = set()

        def cluster(n):
            if n in visited or not 2 <= n < len(fat) // 4:
                raise ValueError("invalid cluster chain")
            visited.add(n)
            return read(start + (n - 2) * CLUSTER, CLUSTER)

        k = u32(boot, 44)
        for name in path:
            buf = cluster(k)
            i = next((p for p in range(0, len(buf), 32) if buf[p:p + 11] == name), None)
            if i is None:
                raise ValueError("missing directory entry")
            if buf[i + 11] != (0x20 if name == path[-1] else 0x10):
                raise ValueError("wrong movie directory entry type")
            k = (struct.unpack_from("<H", buf, i + 20)[0] << 16 |
                 struct.unpack_from("<H", buf, i + 26)[0])
            left = u32(buf, i + 28)
        if not left:
            raise ValueError("empty movie")
        digest = hashlib.sha256()
        with dest.open("xb") as out:
            while left:
                data = cluster(k)[:left]
                digest.update(data)
                out.write(data)
                left -= len(data)
                k = u32(fat, 4 * k) & 0xfffffff
            if k < 0xffffff8:
                raise ValueError("unexpected tail in FAT chain")
    return digest.hexdigest()

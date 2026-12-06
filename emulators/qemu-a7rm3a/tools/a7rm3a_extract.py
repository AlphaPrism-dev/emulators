#!/usr/bin/env python3
"""Prepare private QEMU inputs from individual ILCE-7RM3A partition dumps.

Usage: python3 tools/a7rm3a_extract.py /path/to/Dump

The input directory contains nflashaN.bin and both eMMC boot areas.
Outputs are written to this profile's ignored fw/ and img/ directories.
The source dump is opened read-only. This tool does not distribute firmware.
"""
from __future__ import annotations

import math
from pathlib import Path
import shutil
import struct
import sys


PROFILE = Path(__file__).resolve().parents[1]
USER_OFFSET = 8 * 1024 * 1024
ALIGNMENT = 64 * 1024


class FatRoot:
    """Read a short 8.3-name file chain from a FAT12/16 root directory."""

    def __init__(self, path: Path):
        self.path = path
        with path.open("rb") as f:
            b = f.read(512)
            if len(b) != 512 or b[0] not in (0xEB, 0xE9):
                raise ValueError(f"{path.name}: not a FAT boot sector")
            self.bps = struct.unpack_from("<H", b, 11)[0]
            self.spc = b[13]
            reserved = struct.unpack_from("<H", b, 14)[0]
            nfats = b[16]
            self.nroot = struct.unpack_from("<H", b, 17)[0]
            total = struct.unpack_from("<H", b, 19)[0] or struct.unpack_from("<I", b, 32)[0]
            spf = struct.unpack_from("<H", b, 22)[0] or struct.unpack_from("<I", b, 36)[0]
            if self.bps != 512 or not self.spc or not self.nroot or not spf:
                raise ValueError(f"{path.name}: unsupported FAT geometry")
            self.fat_off = reserved * self.bps
            self.root_off = (reserved + nfats * spf) * self.bps
            self.data_off = self.root_off + math.ceil(self.nroot * 32 / self.bps) * self.bps
            clusters = (total - self.data_off // self.bps) // self.spc
            self.fat12 = clusters < 4085
            f.seek(self.fat_off)
            self.fat = f.read(spf * self.bps)
            f.seek(self.root_off)
            self.root = f.read(self.nroot * 32)

    def read_file(self, wanted: str) -> bytes:
        wanted = wanted.upper()
        end = 0xFF8 if self.fat12 else 0xFFF8
        for pos in range(0, len(self.root), 32):
            entry = self.root[pos:pos + 32]
            if entry[0] == 0:
                break
            if entry[0] == 0xE5 or entry[11] == 0x0F or entry[11] & 0x08:
                continue
            base = entry[:8].decode("latin1").rstrip()
            ext = entry[8:11].decode("latin1").rstrip()
            name = base + ("." + ext if ext else "")
            if name.upper() != wanted:
                continue
            cluster = struct.unpack_from("<H", entry, 26)[0]
            size = struct.unpack_from("<I", entry, 28)[0]
            cluster_bytes = self.spc * self.bps
            result = bytearray()
            seen = set()
            with self.path.open("rb") as f:
                while 2 <= cluster < end and len(result) < size:
                    if cluster in seen:
                        raise ValueError(f"{wanted}: cyclic FAT chain")
                    seen.add(cluster)
                    f.seek(self.data_off + (cluster - 2) * cluster_bytes)
                    block = f.read(cluster_bytes)
                    if not block:
                        break
                    result += block
                    if self.fat12:
                        value = struct.unpack_from("<H", self.fat, cluster + cluster // 2)[0]
                        cluster = value >> 4 if cluster & 1 else value & 0xFFF
                    else:
                        cluster = struct.unpack_from("<H", self.fat, cluster * 2)[0]
            if len(result) < size:
                raise ValueError(f"{wanted}: truncated FAT chain")
            return bytes(result[:size])
        raise ValueError(f"{self.path.name}: {wanted} not found in root directory")


def align(value: int) -> int:
    return (value + ALIGNMENT - 1) // ALIGNMENT * ALIGNMENT


def write_bytes(path: Path, data: bytes) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(data)


def main() -> None:
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    dump = Path(sys.argv[1]).resolve(strict=True)
    if not dump.is_dir():
        raise SystemExit("Dump path must be a directory")

    parts = {}
    for number in range(1, 24):
        path = dump / f"nflasha{number}.bin"
        if path.is_file():
            size = path.stat().st_size
            if size % 512:
                raise SystemExit(f"{path.name}: size is not sector aligned")
            parts[number] = (path, size)
    for required in (2, 3, 5):
        if required not in parts:
            raise SystemExit(f"missing required dump partition nflasha{required}.bin")
    boot_areas = [dump / f"nflashaB{index}.bin" for index in range(2)]
    for boot in boot_areas:
        if not boot.is_file():
            raise SystemExit(f"missing required eMMC boot area {boot.name}")
        if boot.stat().st_size != 4 * 1024 * 1024:
            raise SystemExit(f"{boot.name}: expected a 4 MiB eMMC boot area")

    system = FatRoot(parts[3][0])
    settings = FatRoot(parts[2][0])
    kernel = system.read_file("VMLINUX.BIN")
    initrd = system.read_file("INITRD.IMG")
    avcam = system.read_file("AV-CAM.BIN")
    backup = settings.read_file("BACKUP.BIN")
    kemco = settings.read_file("KEMCO.TXT").decode("ascii", errors="strict")
    if avcam[4:8] != b"ORIL":
        raise SystemExit("AV-CAM.BIN does not have the expected ORIL header")
    if len(backup) < 16 or backup[4:8] != b"\xaa" * 4:
        raise SystemExit("BACKUP.BIN does not have the expected header")
    cmdline = " ".join(kemco.replace("\r", " ").replace("\n", " ").split())
    if not cmdline.startswith("kemco "):
        raise SystemExit("KEMCO.TXT does not start with the expected kemco block")
    cmdline = cmdline.removesuffix(" *").removeprefix("kemco ")

    fw = PROFILE / "fw"
    img = PROFILE / "img"
    write_bytes(fw / "VMLINUX.BIN", kernel)
    write_bytes(fw / "INITRD.IMG", initrd)
    write_bytes(fw / "proc_cmdline", (cmdline + "\n").encode("ascii"))
    write_bytes(fw / "submicro_frames.bin", extract_submicro(parts[5][0]))

    rows = []
    cursor = ALIGNMENT
    for number in range(1, 24):
        if number in parts:
            path, size = parts[number]
            start = align(cursor)
            rows.append((start, size, 1, 0xFFFFFFFF))
            cursor = start + size
        else:
            rows.append((0, 0, 0, 0xFFFFFFFF))

    user_size = align(cursor)
    emmc_size = max(2 * 1024**3, USER_OFFSET + user_size)
    emmc = img / "a7rm3a_emmc.img"
    img.mkdir(parents=True, exist_ok=True)
    with emmc.open("wb") as disk:
        disk.truncate(emmc_size)
        for index, boot in enumerate(boot_areas):
            disk.seek(index * 4 * 1024 * 1024)
            with boot.open("rb") as source:
                shutil.copyfileobj(source, disk, 1024 * 1024)

        header = bytearray(ALIGNMENT)
        header[:8] = b"82461.00"
        struct.pack_into("<I", header, 8, len(rows))
        for index, row in enumerate(rows):
            struct.pack_into("<4I", header, 0x20 + 16 * index, *row)
        disk.seek(USER_OFFSET)
        disk.write(header)
        for number, (path, _size) in parts.items():
            start = rows[number - 1][0]
            disk.seek(USER_OFFSET + start)
            with path.open("rb") as source:
                shutil.copyfileobj(source, disk, 8 * 1024 * 1024)

    print(f"Prepared {len(parts)} captured partitions in a {emmc_size // (1024 * 1024)} MiB eMMC image")
    print("Partition starts are synthesized; this dump does not include the original SDM table.")
    print("Extracted kernel, initrd and power-micro frames into the profile's ignored fw/ directory.")


def _crc16(frame: bytes | bytearray) -> int:
    """CRC-16/CCITT-FALSE over bytes 0..125 (stored LE at 126..127)."""
    crc = 0xFFFF
    for byte in frame[:126]:
        crc ^= byte << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021 if crc & 0x8000 else crc << 1) & 0xFFFF
    return crc


def _frame_ok(frame: bytes | bytearray, kind: int) -> bool:
    return frame[0] == kind and (frame[126] | (frame[127] << 8)) == _crc16(frame)


def extract_submicro(snapshot: Path) -> bytes:
    """Extract RX slot A + slot B (256 bytes) from the WBI snapshot."""
    tools = Path(__file__).resolve().parent
    if str(tools) not in sys.path:
        sys.path.insert(0, str(tools))
    from wbi import Wbi

    w = Wbi(str(snapshot))
    frames = None
    for index, (addr, _v, _osize, _o, _s) in enumerate(w.sections):
        if not 0x02E68000 <= addr < 0x048C6000:
            continue
        data = w.section(index)
        for offset in range(0, len(data) - 0x180, 4):
            for gap in (0x100, 0x80):
                if (
                    data[offset] == 0x20
                    and data[offset + gap] == 0x30
                    and _frame_ok(data[offset:offset + 128], 0x20)
                    and _frame_ok(data[offset + gap:offset + gap + 128], 0x30)
                ):
                    frames = bytearray(
                        data[offset:offset + 128] + data[offset + gap:offset + gap + 128]
                    )
                    break
            if frames:
                break
        if frames:
            break
    if not frames:
        raise ValueError("nflasha5: sub-micro frames not found in the snapshot")

    slot_b = frames[128:]
    pos, end = 4, min(4 + slot_b[2], 126)
    while pos + 4 <= end:
        if slot_b[pos] == 0x03 and slot_b[pos + 1] >= 2:
            slot_b[pos + 5] &= ~0x40
            break
        pos += 4 + slot_b[pos + 1]

    for base, frame in ((0, frames[:128]), (128, slot_b)):
        crc = _crc16(frame)
        frame[126], frame[127] = crc & 0xFF, crc >> 8
        frames[base:base + 128] = frame
    return bytes(frames)


if __name__ == "__main__":
    main()

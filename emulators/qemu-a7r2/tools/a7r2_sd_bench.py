#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Measure A7R II SDHCI SDMA transfers on a disposable, firmware-free qtest board."""
import argparse
import base64
from contextlib import contextmanager
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile
import time

from a7r2_sd import mksd

ROOT = Path(__file__).resolve().parents[1]
QEMU = os.environ.get("A7R2_QEMU", ROOT / "qemu/build/qemu-system-arm")
BASE = 0xf0300000
BUFFER = 0x84000000
SECTOR = 512


class SDHost:
    def __init__(self, vm):
        self.vm = vm

    def qtest(self, line):
        self.vm.stdin.write(line + b"\n")
        self.vm.stdin.flush()
        answer = self.vm.stdout.readline()
        if not answer.startswith(b"OK"):
            raise RuntimeError(f"{line[:28]!r} failed: {answer[:100]!r}")
        return answer[2:].strip()

    def write(self, reg, value, size="l"):
        self.qtest(f"write{size} {BASE + reg:#x} {value:#x}".encode())

    def read(self, reg):
        return int(self.qtest(f"readl {BASE + reg:#x}".encode()), 0)

    def command(self, op, arg=0, flags=0x1a, mode=0):
        self.write(8, arg)
        self.write(12, op << 24 | flags << 16 | mode)

    def init(self, uhs):
        self.write(0x28, 0xf00)
        self.write(0x2c, 7)
        self.command(0, flags=0)
        self.command(8, 0x1aa)
        if self.read(0x10) != 0x1aa:
            raise RuntimeError("SDHC probe failed")
        self.command(55)
        self.command(41, 0x41ff8000 if uhs else 0x40ff8000, 2)
        if uhs:
            self.command(11)
            self.write(0x2c, 3)
            self.write(0x3e, 8, "w")
            self.qtest(b"clock_step 5000000")
            self.write(0x118, 1)
            self.write(0x2c, 7)
            self.qtest(b"clock_step 1000000")
            self.write(0x118, 2)
        self.command(2, flags=9)
        self.command(3)
        rca = self.read(0x10) & 0xffff0000
        if not rca:
            raise RuntimeError("no relative card address")
        self.command(7, rca, 0x1b)
        if uhs:
            self.write(4, 64)
            self.write(0x34, 0x20)
            self.write(0x3e, 0xca, "w")
            self.command(19, flags=0x3a, mode=0x10)
            if not self.read(0x30) & 0x20:
                raise RuntimeError("tuning failed")
            self.write(0x30, 0x20)
        self.write(0x34, 0x03ff8003)

    def transfer(self, sector, length, reading):
        if not (1024 <= length <= 256 * 1024 and length % SECTOR == 0):
            raise ValueError("invalid transfer size")
        self.write(0x30, 0xffffffff)
        self.write(0, BUFFER)
        self.write(4, (length // SECTOR) << 16 | 0x7200)
        self.command(18 if reading else 25, sector, 0x3a, 0x37 if reading else 0x27)
        status = self.read(0x30)
        if (status & 0xffff8002) != 2 or self.read(4) >> 16:
            raise RuntimeError(f"SDMA status {status:#x}, blocks {self.read(4):#x}")

    def stage(self, data):
        self.qtest(f"b64write {BUFFER:#x} {len(data)} ".encode() + base64.b64encode(data))

    def fetch(self, length):
        return base64.b64decode(self.qtest(f"b64read {BUFFER:#x} {length}".encode()),
                                validate=True)


@contextmanager
def sd_board(card, uhs, qemu=QEMU):
    """Attach only a newly generated test image to an isolated qtest board."""
    with tempfile.TemporaryDirectory() as folder:
        kernel = Path(folder) / "empty"
        kernel.write_bytes(bytes(4096))
        machine = "sony-a7r2,research-hle=on" + (",sd-uhs-u3=on" if uhs else "")
        drive = str(card.resolve()).replace(",", ",,")
        args = [qemu, "-accel", "qtest", "-qtest", "stdio", "-qtest-log", "none",
                "-M", machine, "-m", "1024M", "-kernel", kernel, "-display", "none",
                "-serial", "null", "-global", "cxd90014-vph.cpu-sync=off",
                "-drive", f"if=sd,format=raw,file={drive}"]
        with subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as vm:
            try:
                controller = SDHost(vm)
                controller.init(uhs)
                yield controller
            finally:
                vm.terminate()
                vm.wait(timeout=5)


def write_movie(clip, card, sector):
    """Transfer only the payload. The host constructs the two FATs and directory."""
    chunk = 128 * 1024
    elapsed = [0, 0]
    checksums = []
    with sd_board(card, True) as controller, clip.open("rb") as src:
        for reading in (False, True):
            src.seek(0)
            digest = hashlib.sha256()
            for index, data in enumerate(iter(lambda: src.read(chunk), b"")):
                length = max(1024, (len(data) + 511) // SECTOR * SECTOR)
                padded = data.ljust(length, b"\0")
                controller.stage(bytes(length) if reading else padded)
                start = time.monotonic_ns()
                controller.transfer(sector + index * (chunk // SECTOR), length, reading)
                elapsed[reading] += time.monotonic_ns() - start
                if reading:
                    received = controller.fetch(length)
                    if received != padded:
                        raise ValueError(f"movie SDMA mismatch in block {index}")
                    digest.update(received[:len(data)])
                else:
                    digest.update(data)
            checksums.append(digest.hexdigest())
    if checksums[0] != checksums[1]:
        raise ValueError("movie changed during transfer")
    size = clip.stat().st_size
    return dict(bytes=size, sha256=checksums[0], transport="qtest-sdhci",
                write_seconds=elapsed[0] / 1e9,
                write_MB_s=size * 1000 / elapsed[0], read_MB_s=size * 1000 / elapsed[1])


def benchmark(size_kib, mib, uhs, qemu=QEMU):
    chunk = size_kib * 1024
    total = mib << 20
    if size_kib not in (4, 32, 128, 256) or not 1 <= mib <= 128:
        raise ValueError("invalid block size or volume")
    with tempfile.TemporaryDirectory() as folder:
        folder = Path(folder)
        card = folder / "private.img"
        layout = mksd(card)
        start = layout["data"] + 128
        with sd_board(card, uhs, qemu) as controller:
            elapsed = [0, 0]
            expected = hashlib.sha256()
            for reading in (False, True):
                for offset in range(0, total, chunk):
                    payload = hashlib.shake_128(offset.to_bytes(4, "little")).digest(chunk)
                    controller.stage(bytes(chunk) if reading else payload)
                    then = time.monotonic_ns()
                    controller.transfer(start + offset // SECTOR, chunk, reading)
                    elapsed[reading] += time.monotonic_ns() - then
                    if reading:
                        if controller.fetch(chunk) != payload:
                            raise RuntimeError(f"SDMA mismatch at byte {offset}")
                    else:
                        expected.update(payload)
        with card.open("rb") as src:
            src.seek(start * SECTOR)
            actual = hashlib.sha256()
            for _ in range(total // chunk):
                actual.update(src.read(chunk))
        if expected.digest() != actual.digest():
            raise RuntimeError("persisted sectors differ")
        return dict(uhs=uhs, KiB=size_kib, MiB=mib, sha256=actual.hexdigest(),
                    write_MB_s=round(total * 1000 / elapsed[0], 3),
                    read_MB_s=round(total * 1000 / elapsed[1], 3))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mib", type=int, default=4)
    args = parser.parse_args()
    for uhs in (False, True):
        for size in (4, 32, 128, 256):
            print(json.dumps(benchmark(size, args.mib, uhs)), flush=True)


if __name__ == "__main__":
    main()

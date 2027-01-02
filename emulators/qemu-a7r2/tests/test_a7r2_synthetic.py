#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Updater-only preparation tests using invented inputs and a stand-in launcher."""
import hashlib
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

TOOLS = Path(__file__).resolve().parents[1] / "tools"
sys.path.insert(0, str(TOOLS))
import a7r2_sd
import synth_a7r2 as synth
import unpack_a7r2 as unpack


class Synthetic(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)

    def test_exact_package_and_member_bounds(self):
        package, dat = self.root / "test.exe", self.root / "test.dat"
        package.write_bytes(b"prefixDATsuffix")
        with self.assertRaises(ValueError):
            unpack.extract(package, dat)
        self.assertFalse(dat.exists())
        digest = hashlib.sha256(package.read_bytes()).hexdigest()
        with patch.multiple(unpack, SHA256=digest, DAT_START=6, DAT_SIZE=3):
            unpack.extract(package, dat)
            self.assertEqual(dat.read_bytes(), b"DAT")
            with self.assertRaises(FileExistsError):
                unpack.extract(package, dat)

    def test_fat_chains(self):
        for size, bits in [(2, 12), (80, 16)]:
            fat = synth.blank_fat(size << 20)
            self.assertEqual(fat.bits, bits)
            fat.add_file("sample", b"z" * (fat.cluster + 1))
            a, b = fat.fat_offsets
            self.assertEqual(fat.image[a:b], fat.image[b:b + b - a])
            if bits == 12:
                self.assertEqual(fat.image[a + 3:a + 6], b"\x03\xf0\xff")
            else:
                self.assertEqual(struct.unpack_from("<HH", fat.image, a + 4), (3, 65535))
            self.assertEqual(fat.image[fat.data + fat.cluster], ord("z"))

    def test_fat_name_and_capacity(self):
        fat = synth.blank_fat(1 << 20)
        name = "a-long-test-file.bin"
        fat.add_file(name, b"")
        start = fat.root[0][0]
        entries = fat.image[start:start + 96]
        self.assertEqual((entries[0], entries[32], entries[75]), (0x42, 1, 32))
        def piece(entry):
            return entry[1:11] + entry[14:26] + entry[28:32]
        decoded = (piece(entries[32:]) + piece(entries)).decode("utf-16le")
        self.assertEqual(decoded.split("\0")[0], name)
        self.assertEqual(entries[13], entries[45])
        self.assertEqual(entries[90:96], bytes(6))
        with self.assertRaisesRegex(ValueError, "partition full"):
            fat.add_file("large", bytes(1 << 20))
        with self.assertRaises(ValueError):
            synth.blank_fat(12345)

    def test_chinese_work_assets(self):
        work = self.root / "0800_appli/tmp"
        images = work / "images"
        images.mkdir(parents=True)
        (work / "config.spec").write_bytes(b"test config")
        names = ["MYingHeiC-GB18030-SJ_wIcon.ltt", "MYingHeiC-Big5-SJ_wIcon.ltt",
                 "Sony_DI_Icons.ttf"]
        for name in names:
            (images / name).write_bytes(b"fixture/" + name.encode())
        data = synth.volume(self.root, 10, 2 << 20, None)
        # The FAT builder supplies generated short aliases. Check the
        # actual LFN records in the work partition's images directory.
        fat = synth.blank_fat(len(data))
        entry = fat.root[0][0] + 64
        self.assertEqual(data[entry + 43], 0x10)
        self.assertEqual((data[entry + 1:entry + 11] + data[entry + 14:entry + 16])
                         .decode("utf-16le"), "images")
        cluster = struct.unpack_from("<H", data, entry + 58)[0]
        start = fat.data + (cluster - 2) * fat.cluster
        lfns, parts = [], []
        for pos in range(start, start + fat.cluster, 32):
            record = data[pos:pos + 32]
            if not record[0]:
                break
            if record[11] == 15:
                parts.insert(0, record[1:11] + record[14:26] + record[28:32])
            elif parts:
                lfns.append(b"".join(parts).decode("utf-16le").split("\0")[0])
                parts = []
        self.assertEqual(lfns, names)
        for name in names:
            self.assertTrue(b"fixture/" + name.encode() in data)
        (images / names[0]).write_bytes(b"")
        with self.assertRaisesRegex(ValueError, "empty work partition"):
            synth.volume(self.root, 10, 2 << 20, None)

    def test_table_and_overlap(self):
        rows = [(512, 1024, 1, 0), (1536, 512, 3, 0xffffffff)]
        sector = synth.table_sector(rows)
        self.assertEqual(len(sector), 512)
        self.assertEqual(struct.unpack_from("<8sI", sector), (b"82461.00", 2))
        self.assertEqual(struct.unpack_from("<4I", sector, 48), rows[1])
        folder = self.root / "0300_partconf"
        folder.mkdir()
        (folder / "partinf.conf").write_text("512,1024,1,0\n1024,512,1,0\n")
        with self.assertRaisesRegex(ValueError, "overlapping"):
            synth.partitions(self.root)

    def test_unique_log_config(self):
        block = struct.pack("<I", 3372) + b"LGNM" + bytes(3364)
        data = b"prefix" + block + bytes(4)
        self.assertEqual(synth.log_config([b"other", data]), block)
        for sections in ([data, data], [block], [b"\x04\0\0\0LGNM" + bytes(4)], []):
            with self.assertRaises(ValueError):
                synth.log_config(sections)

    def test_factory_template(self):
        folder = self.root / "0110_backup"
        folder.mkdir()
        target = folder / "CX79500_UC2.bin"
        target.write_bytes(bytes(966053))
        (folder / "MainDest.txt").write_text("example\n" + target.name + "\n")
        self.assertEqual(synth.region_backup(self.root), target)
        for invalid in ("", "../CX79500_UC2", "CX79500_*", "CX79500_UNKNOWN"):
            with self.assertRaises(ValueError):
                synth.region_backup(self.root, invalid)
        target.write_bytes(b"short")
        with self.assertRaises(ValueError):
            synth.region_backup(self.root)

    def test_sparse_card(self):
        image = self.root / "card.img"
        layout = a7r2_sd.mksd(image)
        self.assertEqual(image.stat().st_size, 4 << 30)
        self.assertEqual(layout["data"] % 8192, 0)
        with image.open("rb") as src:
            mbr = src.read(512)
            self.assertEqual(mbr[450], 12)
            self.assertEqual(mbr[510:], b"\x55\xaa")
            start, size = struct.unpack_from("<II", mbr, 454)
            self.assertEqual((start, start + size), (8192, 1 << 23))
            src.seek(start * 512)
            boot = src.read(512)
            self.assertEqual(boot[82:90], b"FAT32   ")
            src.seek((start + 6) * 512)
            self.assertEqual(src.read(512), boot)
        with self.assertRaises(FileExistsError):
            a7r2_sd.mksd(image)

    def test_launch_isolation(self):
        (self.root / "tools").mkdir()
        wrapper = self.root / "tools/run_a7r2.sh"
        shutil.copy(TOOLS / wrapper.name, wrapper)
        region = "CX79500_UC2"
        state = self.root / "artifacts/state/synthetic" / region
        state.mkdir(parents=True)
        kernel = self.root / ("artifacts/fw/firmware.tar_unpacked/0700_part_image/"
                              "dev/nflasha3_unpacked_unpacked/vmlinux.bin")
        kernel.parent.mkdir(parents=True)
        kernel.touch()
        env = dict(os.environ, A7R2_QEMU="/bin/echo", A7R2_NAND="owner-nand",
                   A7R2_FRAMES="owner-frames", A7R2_LOADER="owner-loader")

        def run(profile):
            return subprocess.run(["sh", wrapper, "-display", "none"],
                                  env=dict(env, A7R2_SYNTHETIC=profile),
                                  capture_output=True, text=True, timeout=5)

        self.assertNotEqual(run("../owner").returncode, 0)
        self.assertNotEqual(run(region).returncode, 0)
        for name in ("card.img", "a7r2.nand", "submicro_frames.bin", "loader.cpio"):
            (state / name).touch()
        result = run(region)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertNotIn("owner-", result.stdout)
        self.assertEqual(result.stdout.count("synthetic/" + region + "/"), 4)
        self.assertEqual(result.stdout.count("if=sd"), 1)
        self.assertIn("-display none", result.stdout)

    def test_no_dump_fallback(self):
        folder = self.root / "tools"
        folder.mkdir()
        for name in ("prepare_a7r2.py", "synth_a7r2.py", "a7r2_sd.py"):
            shutil.copy(TOOLS / name, folder)
        owner = self.root / "artifacts/dump/NAND.BIN"
        owner.parent.mkdir(parents=True)
        owner.write_bytes(b"untouched")
        result = subprocess.run([sys.executable, "-B", folder / "prepare_a7r2.py", "--synthetic"],
                                capture_output=True, text=True, timeout=5)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("MainDest.txt", result.stderr)
        self.assertFalse((self.root / "artifacts/state").exists())
        self.assertEqual(owner.read_bytes(), b"untouched")


if __name__ == "__main__":
    unittest.main()

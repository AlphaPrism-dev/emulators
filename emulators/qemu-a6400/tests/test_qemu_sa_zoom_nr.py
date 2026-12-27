"""qtest checks for the ILCE-6400 SA1 mode-9 terminal iteration.

The positive cases require three original SABINs and a QEMU-only preset
receipt. The default tests need a built emulator and no private files.
See the SA1 section of the a6400 README.
"""

import hashlib
import os
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from rear_panel import Qmp, hmp_cmd
from test_qemu_opengate_camcore_imola import QEMU, Qtest

SA1 = 0xF35C0000
SA0 = 0xF34C0000
TABLE = 0x23FE8180
START = 0x23FEA000
INTEGRATED = 0xFE000000
ZOOM = 0xFE2CB680
PRESET = 0x3E974400
SHARE = PRESET + 0x4000
RING = 0x3E842400
SPAN = 0x10E000
TICK = 1_000_000_000 // 60
SABIN = os.environ.get("A6400_SABIN_DIR")
PARAMS = os.environ.get("A6400_ZOOM_NR_PRESET")
PROGRAMS = (
    (START, "sa_zima_startup_minna1", 3204,
     "05799cab8f2c231d267bfb8bfa4d46da0146f5b4363bf9caeb48da0ba512601c"),
    (INTEGRATED, "sa_integenc", 380804,
     "be96d41105adf2e6eec8fcb61c0e6422e55ba634b1514918f0e5552bb36a6f67"),
    (ZOOM, "sa_zoom_nr", 94212,
     "0fb1cba28f5b84e366ebf8fefa7bf9e6991cad71f0db290042c9b8b3fd61b735"),
)


def checked(path, size, digest):
    data = path.read_bytes()
    if len(data) != size or hashlib.sha256(data).hexdigest() != digest:
        raise ValueError(f"{path} does not match the ILCE-6400 2.00 input")
    return data


def inputs():
    if not SABIN or not PARAMS:
        raise ValueError("Set both A6400_SABIN_DIR and A6400_ZOOM_NR_PRESET")
    files = {pa: checked(Path(SABIN) / (name + ".bin"), size, pin)
             for pa, name, size, pin in PROGRAMS}
    files[PRESET] = checked(Path(PARAMS), 16384,
                           "7c0863a9acb35523c9574763096e140d8f1ecea3180cf9ce02ba81c3c79de913")
    return files


def table():
    data = bytearray([0xFF] * 64)
    data[6:8] = bytes([0xD9, 0xDE])
    struct.pack_into("<II", data, 0x2C, INTEGRATED + 0x200, ZOOM + 0x200)
    return bytes(data)


def request(bank=0, signal=2, first=0x5C438, second=0xA28):
    data = bytearray(512)
    struct.pack_into("<II", data, 0, 9, PRESET)
    struct.pack_into("<I", data, 0x194, 5)
    struct.pack_into("<15I", data, 0x1C4,
                     9, 1, bank, RING, SPAN, RING, RING, RING + first,
                     RING + second, RING, SPAN, RING, RING, signal, 0)
    return bytes(data)


def expected(data):
    result = bytearray(data)
    for off, value in ((0x1CC, data[0x1CC] ^ 1), (0x1C8, 0), (0x1F8, 3)):
        struct.pack_into("<I", result, off, value)
    return bytes(result)


def boot(q, core=SA1, mask_a=0x80, mask_c=0x80, share=SHARE, mode=0x80000000,
         entry=START + 0x200, descriptor=TABLE):
    for offset, value in ((0x150, descriptor), (0x110, share), (8, mode), (0x30, entry),
                          (0x204, 0xFF), (0x208, mask_c), (0x104, 0xFF),
                          (0x108, mask_a), (0, 1), (4, 1)):
        q.writel(core + offset, value)


def step(q, delay=TICK):
    q.cmd(f"clock_step {delay}")


class Board(unittest.TestCase):
    def board(self, enabled=True, movie=True, extras=()):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        options = list(extras)
        if movie:
            options.extend(["-global", "cxd90014-sa.movie-codec-hle=on"])
        if enabled:
            options.extend(["-global", "cxd90014-sa.zoom-nr-release=on"])
        q = Qtest(options, Path(folder.name) / "qemu.log")
        self.addCleanup(q.close)
        q.write(TABLE, table())
        q.write(SHARE, request())
        for address, data in getattr(self, "images", {}).items():
            for offset in range(0, len(data), 2048):
                q.write(address + offset, data[offset:offset + 2048])
        return q


@unittest.skipUnless(QEMU.is_file(), "build the a6400 QEMU with setup-qemu.sh")
class PublicControls(Board):
    def test_blank_programs_leave_request_untouched(self):
        for enabled in (False, True):
            with self.subTest(enabled=enabled):
                q = self.board(enabled)
                boot(q)
                step(q, 4 * TICK)
                self.assertEqual(q.read(SHARE, 512), request())
                self.assertEqual(q.readl(SA1 + 0x104), 0x80)

    def test_no_read_from_an_unrelated_mailbox(self):
        q = self.board()
        boot(q, entry=0xF35C0030, share=0xF35C0110)
        step(q, 3 * TICK)
        self.assertEqual(q.read(SHARE, 512), request())
        self.assertEqual(q.readl(SA1 + 0x110), 0xF35C0110)


@unittest.skipUnless(QEMU.is_file() and (SABIN or PARAMS), "needs QEMU and private SA1 inputs")
class VerifiedPrograms(Board):
    @classmethod
    def setUpClass(cls):
        cls.images = inputs()

    def test_two_terminal_iterations_and_no_other_writes(self):
        q = self.board()
        before = request()
        q.writel(RING, 0x98765432)
        q.writel(SHARE + 512, 0x67891234)
        boot(q)
        step(q, TICK - 1)
        self.assertEqual(q.read(SHARE, 512), before)
        q.writel(SA1 + 0x104, 0xFF)
        q.writel(SA1 + 0x204, 0xFF)
        step(q, 1)
        self.assertEqual(q.read(SHARE, 512), expected(before))
        step(q, TICK)
        self.assertEqual(q.read(SHARE, 512), expected(before))
        second = request(bank=1, second=0x8800)
        q.write(SHARE, second)
        step(q)
        self.assertEqual(q.read(SHARE, 512), expected(second))
        self.assertEqual(q.readl(RING), 0x98765432)
        self.assertEqual(q.read(PRESET, 16384), self.images[PRESET])
        self.assertEqual(q.readl(SHARE + 512), 0x67891234)
        self.assertEqual(q.readl(SA1 + 0x104), 0)
        self.assertEqual(q.readl(SA1 + 0x204), 0)
        self.assertEqual(q.readl(SA1), 1)
        self.assertEqual(q.readl(SA1 + 4), 1)

    def test_ordinary_processing_and_command_one_are_out_of_scope(self):
        q = self.board()
        q.write(SHARE, request(signal=0))
        boot(q)
        for signal in (0, 1, 3, 4, 0xFFFFFFFF):
            q.writel(SHARE + 0x1F8, signal)
            step(q, 2 * TICK)
            self.assertEqual(q.read(SHARE, 512), request(signal=signal))
        q.writel(SHARE + 0x1F8, 2)
        step(q)
        self.assertEqual(q.read(SHARE, 512), expected(request()))

    def test_each_gate(self):
        for enabled, movie in ((False, True), (True, False)):
            with self.subTest(enabled=enabled, movie=movie):
                q = self.board(enabled, movie)
                boot(q)
                step(q, TICK * 3)
                self.assertEqual(q.read(SHARE, 512), request())
        q = self.board()
        for options in ({"core": SA0}, {"mask_a": 1}, {"mask_c": 0}, {"mode": 0},
                        {"entry": START}, {"descriptor": TABLE + 4}, {"share": SHARE + 1},
                        {"share": 0xFFFFFE00}, {"share": SA1}):
            with self.subTest(options=options):
                boot(q, **options)
                step(q, TICK * 3)
                self.assertEqual(q.read(SHARE, 512), request())
                core = options.get("core", SA1)
                q.writel(core + 4, 0)
                q.writel(core, 0)

    def test_late_program_replacement_and_changed_parameters(self):
        q = self.board()
        for address in (START + 3200, INTEGRATED + 380800, ZOOM + 94208,
                        TABLE + 0x30, PRESET + 0x104):
            with self.subTest(address=hex(address)):
                old = q.readl(address)
                boot(q)
                q.writel(address, old ^ 1)
                step(q)
                self.assertEqual(q.read(SHARE, 512), request())
                q.writel(address, old)
                step(q)
                self.assertEqual(q.read(SHARE, 512), request())
                q.writel(SA1 + 4, 0)
                q.writel(SA1, 0)

    def test_wrong_request_cannot_publish(self):
        q = self.board()
        for off, value in ((0, 8), (4, 0), (8, 1), (0x18C, 1), (0x194, 0), (0x1C4, 8),
                           (0x1C8, 0), (0x1CC, 1), (0x1D0, 0xFFFFFF00), (0x1D4, 0),
                           (0x1D8, RING + 4), (0x1DC, RING - 4), (0x1E0, RING - 4),
                           (0x1E0, RING + SPAN), (0x1E0, RING + 1), (0x1E4, RING + SPAN),
                           (0x1E8, RING + 4), (0x1EC, SPAN - 4), (0x1F0, RING + 4),
                           (0x1F4, RING + SPAN), (0x1FC, 1)):
            with self.subTest(offset=hex(off), value=hex(value)):
                before = bytearray(request())
                struct.pack_into("<I", before, off, value)
                q.write(SHARE, before)
                boot(q)
                step(q)
                self.assertEqual(q.read(SHARE, 512), before)
                q.writel(SA1 + 4, 0)
                q.writel(SA1, 0)

    def test_selected_cursor_upper_boundary_after_rearm(self):
        q = self.board()
        boot(q)
        step(q)
        self.assertEqual(q.read(SHARE, 512), expected(request()))
        before = request(bank=1, second=SPAN)
        q.write(SHARE, before)
        step(q)
        self.assertEqual(q.read(SHARE, 512), before)

    def test_stop_or_replace_before_tick(self):
        for off in (0, 4, 8, 0x30, 0x110, 0x150):
            with self.subTest(off=off):
                q = self.board()
                boot(q)
                step(q, TICK - 1)
                q.writel(SA1 + off, 0)
                step(q, 2 * TICK)
                self.assertEqual(q.read(SHARE, 512), request())

    def test_idle_active_and_fresh_process_restore(self):
        image_tool = QEMU.with_name("qemu-img")
        if not image_tool.is_file():
            self.skipTest("build qemu-img to exercise VMState")
        with tempfile.TemporaryDirectory() as root:
            image = Path(root) / "snapshot.qcow2"
            subprocess.run([image_tool, "create", "-q", "-f", "qcow2", image, "16M"],
                           check=True, timeout=15)
            for first in (True, False):
                sock = Path(root) / ("src" if first else "dst")
                # This qtest executes no guest code. On Darwin four dummy
                # vCPUs can hang in pause_all_vcpus during HMP save/load.
                q = self.board(extras=("-smp", "1", "-qmp", f"unix:{sock},server=on,wait=off",
                                       "-drive", f"if=none,id=case,file={image},format=qcow2"))
                client = Qmp(sock, q.proc)
                self.addCleanup(client.close)
                client.socket.settimeout(45)

                second = request(bank=1, second=0x8800)
                if first:
                    self.assertEqual(hmp_cmd(client, "savevm idle").strip(), "")
                    boot(q)
                    step(q)
                    self.assertEqual(q.read(SHARE, 512), expected(request()))
                    q.write(SHARE, second)
                    step(q, TICK // 2)
                    self.assertEqual(hmp_cmd(client, "savevm pending").strip(), "")
                    self.assertEqual(hmp_cmd(client, "loadvm idle").strip(), "")
                    self.assertEqual(q.read(SHARE, 512), request())
                    step(q, 1)
                else:
                    # The absolute timer deadline migrates. The qtest driver's
                    # virtual clock belongs to its process and does not rewind.
                    step(q, TICK + TICK // 2 + 1)
                self.assertEqual(hmp_cmd(client, "loadvm pending").strip(), "")
                self.assertEqual(q.read(SHARE, 512), second)
                step(q, TICK - TICK // 2 - 2)
                self.assertEqual(q.read(SHARE, 512), second)
                step(q, 1)
                self.assertEqual(q.read(SHARE, 512), expected(second))
                q.write(SHARE, request())
                client.command("system_reset")
                step(q, 2 * TICK)
                self.assertEqual(q.readl(SA1), 0)
                self.assertEqual(q.read(SHARE, 512), request())
                boot(q)
                self.assertEqual(hmp_cmd(client, "loadvm idle").strip(), "")
                step(q, 2 * TICK)
                self.assertEqual(q.readl(SA1), 0)
                self.assertEqual(q.read(SHARE, 512), request())
                # Close the first process before opening the same snapshot disk.
                self.doCleanups()

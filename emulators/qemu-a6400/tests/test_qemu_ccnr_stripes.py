"""ILCE-6400 paired CCNR output tests. All buffers belong to a disposable qtest VM."""
import base64
import hashlib
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_qemu_opengate_camcore_imola import QEMU, Qtest

BASE = 0x27000000
LEFT, RIGHT = 0xF3850000, 0xF3950000
FRAME = 3840 * 2160
MARKER = b"\xa5" * 16


def setup(q, bank, base=BASE, changes=None):
    side = int(bank == RIGHT)
    registers = {
        0x24: 1984, 0x28: 2160, 0x2C: 1984, 0x30: 540,
        0xA0: side, 0xF8: side * 1856, 0x46C: 7680, 0x4A4: base + 1920 * side,
        0x4B0: 64 * (1 + side), 0x1C00: 1, 0x1C04: 2 - side, 0x1C30: side,
        0x2028: 1920, 0x202C: 540, 0x3028: 1920, 0x302C: 2160,
    }
    for offset, value in (registers | (changes or {})).items():
        q.writel(bank + offset, value)


def kick(q, bank):
    q.writel(bank + 0x500, 1)
    q.cmd("clock_step 200000")


def digest(q, base, size):
    result = hashlib.sha256()
    for pos in range(0, size, 65536):
        n = min(65536, size - pos)
        value = q.cmd(f"b64read {base+pos:#x} {n}").split()[1]
        chunk = base64.b64decode(value, validate=True)
        if len(chunk) != n:
            raise ValueError(f"Short read at {base+pos:#x}")
        result.update(chunk)
    return result.hexdigest()


def bars(width, height):
    first = bytes((235, 210, 170, 145, 106, 81, 41, 16)[i*8//width] for i in range(width))
    ramp = bytes(255*i//(width-1) for i in range(width))
    group = bytes(16 if (i*16//width) % 2 else 235 for i in range(width))
    return first * (3*height//4) + ramp * (7*height//8-3*height//4) + group * (height-7*height//8)


@unittest.skipUnless(QEMU.is_file(), f"missing {QEMU}")
class CcnrMovieStripes(unittest.TestCase):
    def board(self, enabled=True, source="bars"):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        option = "" if enabled is None else ",ccnr-movie-stripes=" + ("on" if enabled else "off")
        q = Qtest(["-smp", "1", "-M", f"liveview-source={source}{option}"], Path(temp.name) / "qemu.log")
        self.addCleanup(q.close)
        return q

    def test_default_and_explicit_off_keep_overlapping_local_writes(self):
        for enabled in (None, False):
            with self.subTest(enabled=enabled):
                q = self.board(enabled)
                for bank in LEFT, RIGHT:
                    setup(q, bank)
                    kick(q, bank)
                local = bars(1984, 2160)
                expected = (local[:1920] + local).ljust(FRAME, b"\0")
                self.assertEqual(digest(q, BASE, FRAME), hashlib.sha256(expected).hexdigest())
                self.assertEqual(digest(q, BASE, FRAME),
                                 "7598dde2fd234a0a23ab26a3f78a91aafcf101637675570b15572ec6f1852759")

    def test_each_kick_owns_only_its_columns(self):
        q = self.board()
        q.cmd(f"memset {BASE-16:#x} {FRAME+32} 0xa5")
        expected = bars(3840, 2160)
        left = b"".join(expected[x:x+1920] + MARKER*120 for x in range(0, FRAME, 3840))
        setup(q, LEFT)
        kick(q, LEFT)
        self.assertEqual(digest(q, BASE, FRAME), hashlib.sha256(left).hexdigest())
        setup(q, RIGHT)
        kick(q, RIGHT)
        self.assertEqual(digest(q, BASE, FRAME), hashlib.sha256(expected).hexdigest())
        self.assertEqual(q.read(BASE-16, 16), MARKER)
        self.assertEqual(q.read(BASE+FRAME, 16), MARKER)

    def test_right_first_and_all_six_images(self):
        q = self.board(source="ramp")
        for i in range(6):
            base = BASE + FRAME*i
            setup(q, RIGHT, base)
            kick(q, RIGHT)
            self.assertEqual(q.read(base, 1920), bytes(1920))
            self.assertEqual(q.read(base+1920, 1), b"\x60")
            setup(q, LEFT, base)
            kick(q, LEFT)
            for x, y in ((18, 123), (1919, 1079), (1920, 1079), (3839, 2159)):
                value = x * 192 // 3840 + y * 63 // 2160
                if 1440 <= x < 2400 and 810 <= y < 1350:
                    value = 255 - value
                self.assertEqual(q.read(base + 3840*y + x, 1), bytes([value]))

    def test_no_source_and_single_hd_are_unchanged(self):
        q = self.board(source="none")
        q.write(BASE, MARKER)
        setup(q, LEFT)
        kick(q, LEFT)
        self.assertEqual(q.read(BASE, 16), MARKER)
        q = self.board()
        setup(q, LEFT, changes={0x24: 1920, 0x28: 1080, 0x2C: 1920, 0x30: 648, 0x46C: 3840})
        kick(q, LEFT)
        self.assertEqual(digest(q, BASE, 1920*1080),
                         "18bce65b9258b4917a650969d605d90cd770cd65f24df854ca3915d5799c167f")

    def test_all_geometry_words_and_ring_membership_matter(self):
        q = self.board()
        for bank in LEFT, RIGHT:
            at = BASE + (1920 if bank == RIGHT else 0)
            for off in (0x24, 0x28, 0x2C, 0x30, 0xA0, 0xF8, 0x46C, 0x4B0,
                        0x1C00, 0x1C04, 0x1C30, 0x2028, 0x202C, 0x3028, 0x302C):
                with self.subTest(bank=bank, offset=off):
                    setup(q, bank)
                    q.writel(bank+off, q.readl(bank+off) ^ 1)
                    self.no_tail(q, bank, at)
            for offset in (-4, 4, 6*FRAME):
                with self.subTest(bank=bank, offset=offset):
                    setup(q, bank, BASE+offset)
                    self.no_tail(q, bank, at+offset)

    def no_tail(self, q, bank, at):
        address = at+3840*2159
        q.write(address, MARKER)
        kick(q, bank)
        self.assertEqual(q.read(address, 16), MARKER)

    def test_restore_local_geometry_with_same_cached_dimensions(self):
        q = self.board()
        setup(q, RIGHT)
        kick(q, RIGHT)
        self.assertEqual(q.read(BASE+1920, 1), bytes([106]))
        # Same active width and height, but a different source domain and pitch.
        setup(q, RIGHT, changes={0x24: 1920, 0x2C: 1920})
        kick(q, RIGHT)
        self.assertEqual(q.read(BASE+1920, 1), bytes([235]))
        setup(q, RIGHT)
        kick(q, RIGHT)
        self.assertEqual(q.read(BASE+1920, 1), bytes([106]))

    def test_timing_and_status_clear_are_per_bank(self):
        q = self.board()
        setup(q, LEFT)
        q.writel(LEFT+0x614, 1)
        q.writel(LEFT+0x500, 1)
        q.cmd("clock_step 199999")
        self.assertEqual(q.readl(LEFT+0x500), 1)
        self.assertEqual(q.readl(LEFT+0x604), 0)
        q.cmd("clock_step 1")
        self.assertEqual(q.readl(LEFT+0x500), 0)
        self.assertEqual(q.readl(LEFT+0x604), 1)
        self.assertEqual(q.readl(RIGHT+0x604), 0)
        q.writel(LEFT+0x610, 1)
        self.assertEqual(q.readl(LEFT+0x604), 0)

    def test_reject_other_profiles_and_missing_model(self):
        for machine in ("sony-a6400", "sony-a7c,movie-codec-hle=on",
                        "sony-a6400,camera-model=ilce_6400a,movie-codec-hle=on"):
            with self.subTest(machine=machine):
                run = subprocess.run([str(QEMU), "-M", machine+",ccnr-movie-stripes=on",
                                      "-display", "none", "-accel", "qtest", "-nodefaults"],
                                     capture_output=True, timeout=10, check=False)
                self.assertNotEqual(run.returncode, 0)
                self.assertIn(b"ccnr-movie-stripes=on requires ILCE-6400", run.stderr)


if __name__ == "__main__":
    unittest.main()

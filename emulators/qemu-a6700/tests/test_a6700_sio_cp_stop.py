"""The CP's SIO frame completes only after its stop (``sio-cp-stop`` test block of a6700-sio.c) on the host compiler.

No QEMU, camera or firmware image. Skipped when no C compiler is found.
"""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

SRC = (Path(__file__).resolve().parents[1] / "hw/misc/a6700-sio.c").read_text(encoding="utf-8")
BEGIN = SRC.index("/* test-block-begin: sio-cp-stop */")
BLOCK = SRC[BEGIN:SRC.index("/* test-block-end: sio-cp-stop */")]

# argv: end, next boundary, then the times of the CP's resumes.  Prints per resume: the end-of-T timer and the stop asked.
HARNESS = r"""
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#define A6700_SIO_SETTLE_NS 64
#define A6700_SIO_DW_GRAIN_NS 32
#define MAX(a, b) ((a) > (b) ? (a) : (b))
static int64_t next_ns, now_ns, asked;
static bool cut(int64_t ns)
{
    asked = ns;
    return ns > now_ns && ns < next_ns && ns + A6700_SIO_SETTLE_NS < next_ns;
}
static bool (*sio_cut_fn)(int64_t) = cut;
@BLOCK@
int main(int argc, char **argv)
{
    int64_t end = atoll(argv[1]);

    next_ns = atoll(argv[2]);
    sio_cp_stopped = false;
    sio_cp_ask(end);
    for (int i = 3; i < argc; i++) {
        now_ns = atoll(argv[i]);
        if (now_ns >= next_ns) {
            next_ns += 250000;
        }
        asked = 0;
        int64_t at = sio_cp_resume(now_ns, end);
        printf("%lld %lld %d\n", (long long)at, (long long)asked, sio_cp_stopped);
    }
    return 0;
}
"""


@unittest.skipUnless(shutil.which("gcc") or shutil.which("cc"), "no C compiler")
class SioCpStop(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        d = Path(cls.tmp.name)
        (d / "h.c").write_text(HARNESS.replace("@BLOCK@", BLOCK), encoding="utf-8")
        cls.exe = d / "h"
        subprocess.run([shutil.which("gcc") or shutil.which("cc"), "-o", str(cls.exe), str(d / "h.c")], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def resumes(self, end, boundary, *times):
        out = subprocess.run([str(self.exe), *map(str, (end, boundary, *times))], check=True, capture_output=True)
        return [tuple(map(int, line.split())) for line in out.stdout.decode().splitlines()]

    def test_a_stop_at_the_end_of_the_round_completes_the_frame_then(self):
        """df-19: T ends inside the open round, so the cut fires at the round's end, 136 ns late."""
        end = 13_502_959_966
        self.assertEqual(self.resumes(end, 13_503_149_000, end + 136), [(end + 136, 0, 1)])

    def test_a_stop_on_time_leaves_the_timer_behind_darwins_cut(self):
        self.assertEqual(self.resumes(1000, 9000, 1000), [(1064, 0, 1)])

    def test_a_boundary_before_the_end_asks_for_the_stop_again(self):
        self.assertEqual(self.resumes(5000, 4000, 4000, 5000), [(0, 5000, 0), (5064, 0, 1)])

    def test_a_boundary_at_the_end_needs_one_more_stop(self):
        """Darwin has run only to the boundary: its event at the end has not fired."""
        self.assertEqual(self.resumes(5000, 5000, 5000, 5064), [(0, 5064, 0), (5064, 0, 1)])

    def test_a_boundary_a_grain_or_more_after_the_end_asks_for_no_stop(self):
        """en-78, fc/r37: Darwin stops up to 31 ns late at the boundary and may stand past end + SETTLE already."""
        for gap in (32, 54, 63):
            self.assertEqual(self.resumes(5000 - gap, 5000, 5000), [(5064 - gap, 0, 1)], gap)
        for gap in (1, 31):
            self.assertEqual(self.resumes(5000 - gap, 5000, 5000), [(0, 5064, 0)], gap)


if __name__ == "__main__":
    unittest.main()

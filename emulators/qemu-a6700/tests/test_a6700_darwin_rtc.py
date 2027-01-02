"""Darwin RTC as a set, running clock (plan bu-state): the clock-valid rule of the firmware (WTCR1 RUN, 0xC800), the
power-on state of the backup supply, the advance with the guest's virtual clock, SRST (type 1) and the time-set start
(type 2, 0xC8BA).

No QEMU, camera or firmware image. The block between ``test-block-begin/end: darwin-rtc`` in
``hw/arm/sony-a6700-darwin.c`` is compiled with the host C compiler and driven from stdin. Skipped without a C compiler.
"""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

SRC = (Path(__file__).resolve().parents[1] / "hw/arm/sony-a6700-darwin.c").read_text(encoding="utf-8")

HARNESS = r"""
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
@BODY@
int main(void)
{
    static DwRtc r;
    char cmd[16];
    unsigned o, size;
    unsigned long long v, now = 0;

    dw_rtc_reset(&r, 0);
    while (scanf("%15s", cmd) == 1) {
        if (!strcmp(cmd, "now")) {
            scanf("%llu", &now);
        } else if (!strcmp(cmd, "wr")) {
            scanf("%x %u %llx", &o, &size, &v);
            dw_rtc_write(&r, o, size, (uint32_t)v, (int64_t)now);
        } else if (!strcmp(cmd, "rd")) {
            scanf("%x %u", &o, &size);
            printf("%x\n", dw_rtc_read(&r, o, size));
        }
    }
    return 0;
}
"""


def _block_text() -> str:
    start = SRC.index("/* test-block-begin: darwin-rtc */")
    end = SRC.index("/* test-block-end: darwin-rtc */")
    return SRC[start:end]


SEC = 1_000_000_000


def clock(now_s):
    """What the firmware's 0xC800 does with a running clock: CREAD, then WTSR..WTYR."""
    return ["now %d" % (now_s * SEC), "wr 4 1 1", "rd 4 1"] + [f"rd {o:x} 1" for o in (0xC, 0xD, 0xE, 0xF, 0x11, 0x12)]


@unittest.skipUnless(shutil.which("gcc") or shutil.which("cc"), "no C compiler")
class DarwinRtc(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        d = Path(cls.tmp.name)
        (d / "h.c").write_text(HARNESS.replace("@BODY@", _block_text()), encoding="utf-8")
        cls.exe = d / "h"
        cc = shutil.which("gcc") or shutil.which("cc")
        subprocess.run([cc, "-O1", "-Wall", "-o", str(cls.exe), str(d / "h.c")], check=True, capture_output=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_cmds(self, cmds):
        res = subprocess.run([str(self.exe)], input="\n".join(cmds) + "\n", capture_output=True, text=True, check=True)
        return res.stdout.split()

    def test_power_on_clock_is_valid_and_reads_the_default_date_then_advances_with_guest_time(self):
        out = self.run_cmds(["rd 0 1"] + clock(0) + clock(3725 + 86400 * 20))
        self.assertEqual(out[0], "5")                                   # ST and RUN: the firmware's 0xC800 sees type 2
        self.assertEqual(out[1], "0")                                   # CREAD self-cleared
        # sec, min, hour, day, month, year of 2026-12-13 12:00:00, BCD
        self.assertEqual(out[2:8], ["0", "0", "12", "13", "12", "26"])
        # 1 h 2 min 5 s later, and 20 days later: 2026-12-13 + 20 days = 2027-01-02, rolls the year
        self.assertEqual(out[9:15], ["5", "2", "13", "2", "1", "27"])

    def test_srst_gives_type_1_and_a_time_set_starts_the_clock_again_type_2(self):
        out = self.run_cmds([
            "wr 0 1 8", "rd 0 1",                                         # 0xC7E4: SRST; polled until bits 3 and 2 clear
            # 0xC8BA: time bytes 2030-02-28 23:59:58, then ST, then RUN is polled
            "wr 12 1 30", "wr 11 1 02", "wr f 1 28", "wr e 1 23", "wr d 1 59", "wr c 1 58",
            "now 0", "wr 0 1 1", "rd 0 1"] + clock(3) + [
            "rd 20 1", "wr 20 1 0", "rd 21 1"])
        self.assertEqual(out[0], "0")                                     # stopped: RUN clear, SRST self-cleared
        self.assertEqual(out[1], "5")                                     # started: RUN set
        # 3 s after the start: 2030-03-01 00:00:01 (2030 is no leap year)
        self.assertEqual(out[3:9], ["1", "0", "0", "1", "3", "30"])
        self.assertEqual(out[10], "2")                                    # WTCLKM follows WTCLKS = 0

    def test_a_time_write_while_running_rebases_when_bit5_is_cleared(self):
        out = self.run_cmds(["now %d" % (10 * SEC), "wr 0 1 25", "wr 12 1 31", "wr 11 1 12", "wr f 1 31", "wr e 1 23",
                             "wr d 1 59", "wr c 1 59", "wr 0 1 5"] + clock(12))
        self.assertEqual(out[1:7], ["1", "0", "0", "1", "1", "32"])       # 2 s after 2031-12-31 23:59:59

    def test_a_stopped_clock_does_not_latch_a_time(self):
        out = self.run_cmds(["wr 0 1 8", "wr c 1 11", "wr 4 1 1", "rd c 1", "rd 4 1"])
        self.assertEqual(out, ["11", "0"])                                # CREAD self-clears but latches nothing


if __name__ == "__main__":
    unittest.main()

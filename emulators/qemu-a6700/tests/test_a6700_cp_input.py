"""CP dial and touch models (cp-input): the ``cp-input`` test block of sony-a6700-cp.c on the host compiler.

No QEMU, camera or firmware image. Skipped when no C compiler is found.
"""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

SRC = (Path(__file__).resolve().parents[1] / "hw/arm/sony-a6700-cp.c").read_text(encoding="utf-8")
BEGIN = SRC.index("/* test-block-begin: cp-input */")
BLOCK = SRC[BEGIN:SRC.index("/* test-block-end: cp-input */")]

HARNESS = r"""
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
@BLOCK@
int main(void)
{
    static uint32_t tpu[16];
    char cmd[64], s[64];
    unsigned a, b;
    int d, n;
    static uint32_t i2c[0x400];                     /* the window's stored words */

    cp_tc.reg = i2c;
    while (scanf("%63s", cmd) == 1) {
        if (!strcmp(cmd, "tok")) {
            scanf("%63s", s);
            if (cp_dial_token(s, &d, &n)) {
                printf("%d %d\n", d, n);
            } else {
                printf("bad\n");
            }
        } else if (!strcmp(cmd, "tpu")) {           /* tpu mode run counts */
            scanf("%u %u %d", &a, &b, &n);
            tpu[1] = a;
            tpu[11] = b;
            d = cp_dial_tpu_step(tpu, n);
            printf("%d %u\n", d, tpu[5]);
        } else if (!strcmp(cmd, "wr")) {
            scanf("%x %x", &a, &b);
            cp_touch_i2c_write(&cp_tc, a, b);
        } else if (!strcmp(cmd, "rd")) {
            scanf("%x", &a);
            printf("%x\n", cp_touch_i2c_read(&cp_tc, a));
        } else if (!strcmp(cmd, "touch")) {
            scanf("%63s", s);
            d = cp_touch_request(&cp_tc, s);
            printf("%d %d\n", d, cp_tc.int_low);
        } else if (!strcmp(cmd, "near")) {
            scanf("%u", &a);
            cp_tc.eye_near = a;
        } else if (!strcmp(cmd, "int")) {
            printf("%d\n", cp_tc.int_low);
        }
    }
    return 0;
}
"""


def read_frame():
    """Register pointer 0x02, then a restarted 5-byte read ending in STOP, then drain the FIFO."""
    return (["wr 10 02", "wr 10 500"] + ["wr 10 100"] * 3 + ["wr 10 300"] + ["rd 10"] * 5)


@unittest.skipUnless(shutil.which("gcc") or shutil.which("cc"), "no C compiler")
class CpInput(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        d = Path(cls.tmp.name)
        (d / "h.c").write_text(HARNESS.replace("@BLOCK@", BLOCK), encoding="utf-8")
        cls.exe = d / "h"
        cc = shutil.which("gcc") or shutil.which("cc")
        subprocess.run([cc, "-O1", "-Wall", "-Werror=implicit-function-declaration", "-o", str(cls.exe),
                        str(d / "h.c")], check=True, capture_output=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_cmds(self, cmds):
        res = subprocess.run([str(self.exe)], input="\n".join(cmds) + "\n", capture_output=True, text=True, check=True)
        return res.stdout.splitlines()

    def test_dial_tokens(self):
        out = self.run_cmds([f"tok {t}" for t in ("rear:+1", "wheel:-2", "front:32", "rear:0", "rear:33",
                                                  "rea:1", "front:", "front:1x")])
        self.assertEqual(out, ["0 1", "1 -2", "2 32", "bad", "bad", "bad", "bad", "bad"])

    def test_tpu_counts_only_while_running_in_phase_mode(self):
        out = self.run_cmds(["tpu 4 0 1", "tpu 0 1 1", "tpu 4 1 -1", "tpu 4 1 5"])
        self.assertEqual(out, ["0 0", "0 0", "1 65535", "1 4"])

    def test_touch_press_contact_and_lift(self):
        setup = ["wr 4 20", "wr 6c 1"]
        cmds = ["touch 100,200,move", "touch 720,0,down"] + setup + ["touch 700,300,down"] + read_frame()
        cmds += ["int"] + read_frame() + ["touch 700,300,up"] + read_frame() + read_frame()
        out = self.run_cmds(cmds)
        self.assertEqual(out[:3], ["0 0", "0 0", "1 1"])
        frames = [out[3:8], out[9:14], out[15:20], out[20:25]]
        self.assertEqual(frames[0], ["1", "2", "bc", "1", "2c"])      # count, event 0 + x, id + y
        self.assertEqual(out[8], "0")                                 # the read releases INT
        self.assertEqual(frames[1][:2], ["1", "82"])                  # contact
        self.assertEqual(out[14], "1 1")
        self.assertEqual(frames[2][:2], ["0", "42"])                  # lift
        self.assertEqual(frames[3][:2], ["0", "c2"])                  # nothing

    def test_unanswered_address_aborts(self):
        """TX_EMPTY for any target; the data command ends in TX_ABRT (7-bit NOACK) and STOP_DET until cleared."""
        out = self.run_cmds(["wr 4 39", "wr 6c 1", "rd 34", "wr 10 02", "wr 10 300", "rd 34", "rd 80", "rd 78",
                             "rd 54", "rd 34"])
        self.assertEqual(out, ["10", "250", "1", "0", "0", "210"])

    def test_eye_sensor_reports_proximity_only_when_enabled_and_near(self):
        read_ps = ["wr 10 44", "wr 10 500", "wr 10 300", "rd 10", "rd 10"]
        enable = ["wr 10 41", "wr 10 41", "wr 10 26a"]
        out = self.run_cmds(["wr 4 38", "wr 6c 1", "near 1"] + read_ps + enable + read_ps + ["near 0"] + read_ps)
        self.assertEqual(out, ["0", "0", "0", "8", "0", "0"])


if __name__ == "__main__":
    unittest.main()

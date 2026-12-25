"""plan AV: the P09 -> port 17 pin 16 wire (Darwin pad level, CP line queue, GPIOINT condition stage).

No QEMU, camera or firmware image. The three ``test-block-begin/end`` blocks (``darwin-line`` in sony-a6700-darwin.c,
``sio-line`` in a6700-sio.c, ``cp-gpioint-stage`` in sony-a6700-cp.c) are compiled with the host C compiler against
stubs and driven from stdin. The QEMU glue (the link, the GIC, the GPIO device) is not covered; it needs a QEMU build.
Skipped when no C compiler is found.
"""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def block(rel: str, name: str) -> str:
    src = (ROOT / rel).read_text(encoding="utf-8")
    start = src.index(f"/* test-block-begin: {name} */")
    return src[start:src.index(f"/* test-block-end: {name} */")]


HARNESS = r"""
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#define BIT(n) (1u << (n))
#define SIO_LINE_MAX 64
#define SIO_LINE_TICK_NS 33333333
#define CP_GPIOINT_NPIN 24
typedef int qemu_irq;
static int level[CP_GPIOINT_NPIN], rises[CP_GPIOINT_NPIN];
static void qemu_set_irq(qemu_irq n, int v)
{
    if (v && !level[n]) {
        rises[n]++;
    }
    level[n] = v;
}
@DARWIN@
@SIO@
@GPIOINT@
int main(void)
{
    char cmd[32];
    SioLine q[SIO_LINE_MAX];
    unsigned qn = 0, a, b, c, i;
    long long st, now, end;

    for (i = 0; i < CP_GPIOINT_NPIN; i++) {
        cp_gpioint_out[i] = i;
    }
    while (scanf("%31s", cmd) == 1) {
        if (!strcmp(cmd, "p09")) {
            scanf("%x %x %x", &a, &b, &c);
            printf("%d\n", dw_p09_level(a, b, c));
        } else if (!strcmp(cmd, "ins")) {
            SioLine l;
            scanf("%lld %u", &st, &a);
            l.stamp = st; l.id = 1; l.level = a;
            printf("%d\n", sio_line_insert(q, &qn, l));
        } else if (!strcmp(cmd, "order")) {
            for (i = 0; i < qn; i++) {
                printf("%lld:%u ", (long long)q[i].stamp, q[i].level);
            }
            printf("\n");
        } else if (!strcmp(cmd, "late")) {
            scanf("%lld %lld %lld", &now, &st, &end);
            printf("%d\n", sio_line_late(now, st, end));
        } else if (!strcmp(cmd, "reg")) {          /* reg index value */
            scanf("%u %x", &a, &b);
            cp_gpioint_reg[a] = b;
            cp_gpioint_resample();
            printf("ok\n");
        } else if (!strcmp(cmd, "pin")) {          /* pin n level */
            scanf("%u %u", &a, &b);
            cp_gpioint_in(NULL, a, b);
            printf("ok\n");
        } else if (!strcmp(cmd, "rises")) {
            scanf("%u", &a);
            printf("%d %d\n", rises[a], level[a]);
        } else if (!strcmp(cmd, "reset")) {
            cp_gpioint_reset(NULL);
            printf("ok\n");
        }
    }
    return 0;
}
"""

# the Backup loader values (plan AV section 3)
LOADER = ["reg 0 100", "reg 1 100", "reg 2 a3e0d7", "reg 3 dae0d7", "reg 4 fbe1d7"]


@unittest.skipUnless(shutil.which("gcc") or shutil.which("cc"), "no C compiler")
class AvLine(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        d = Path(cls.tmp.name)
        text = (HARNESS.replace("@DARWIN@", block("hw/arm/sony-a6700-darwin.c", "darwin-line"))
                .replace("@SIO@", block("hw/misc/a6700-sio.c", "sio-line"))
                .replace("@GPIOINT@", block("hw/arm/sony-a6700-cp.c", "cp-gpioint-stage")))
        (d / "h.c").write_text(text, encoding="utf-8")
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

    def test_p09_level_is_the_output_latch_of_a_gpio_output(self):
        out = self.run_cmds(["p09 0 200 200", "p09 0 200 0", "p09 0 0 200", "p09 200 200 200"])
        self.assertEqual(out, ["1", "0", "0", "0"])

    def test_lines_keep_stamp_order_and_arrival_order_on_equal_stamps(self):
        out = self.run_cmds(["ins 300 0", "ins 100 1", "ins 100 0", "ins 200 1", "order"])
        self.assertEqual(out[-1].split(), ["100:1", "100:0", "200:1", "300:0"])

    def test_a_line_more_than_a_tick_after_its_frame_is_late(self):
        out = self.run_cmds(["late 34500000 1400000 1000000",  # follows the frame within a tick, measured from its end
                             "late 34000000 1400000 1000000",
                             "late 30000000 1000 0",           # no CP frame: no deadline
                             "late 134000000 1000 0",          # a boundary up to 100 ms away is not late
                             "late 134000000 50000000 1000000"])  # stamped more than a tick after the frame end: no deadline
        self.assertEqual(out, ["1", "0", "0", "0", "0"])

    def test_pin_16_rising_gives_one_pulse_and_falling_none(self):
        out = self.run_cmds(LOADER + ["pin 16 0", "pin 16 1", "pin 16 1", "rises 16", "pin 16 0", "rises 16"])
        self.assertEqual(out[-3], "1 0")
        self.assertEqual(out[-1], "1 0")

    def test_pins_15_and_17_pulse_on_both_edges(self):
        out = self.run_cmds(LOADER + ["pin 15 0", "pin 17 0", "pin 15 1", "pin 15 0", "pin 17 1", "pin 17 0",
                                      "rises 15", "rises 17"])
        self.assertEqual(out[-2:], ["2 0", "2 0"])

    def test_registers_set_after_the_level_do_not_pulse(self):
        out = self.run_cmds(["pin 16 1"] + LOADER + ["rises 16"])
        self.assertEqual(out[-1], "0 0")

    def test_oemask_zero_holds_the_output_low(self):
        out = self.run_cmds(LOADER + ["reg 4 0", "pin 16 0", "pin 16 1", "rises 16"])
        self.assertEqual(out[-1], "0 0")

    def test_inversion_turns_a_falling_pin_into_a_rising_edge(self):
        out = self.run_cmds(LOADER + ["reg 0 10100", "pin 16 1", "pin 16 0", "rises 16"])
        self.assertEqual(out[-1], "1 0")

    def test_level_mode_holds_the_output_while_the_condition_holds(self):
        out = self.run_cmds(LOADER + ["reg 1 10100", "pin 16 0", "pin 16 1", "rises 16", "pin 16 0", "rises 16"])
        self.assertEqual(out[-3], "1 1")
        self.assertEqual(out[-1], "1 0")

    def test_reset_clears_the_registers_and_the_outputs(self):
        out = self.run_cmds(LOADER + ["pin 16 0", "pin 16 1", "reset", "pin 16 0", "pin 16 1", "rises 16"])
        self.assertEqual(out[-1], "1 0")


if __name__ == "__main__":
    unittest.main()

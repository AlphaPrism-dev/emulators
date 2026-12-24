"""CP user-control inputs (bv-controls): ADC idle values, the setter token parser, an idle level and a press.

No QEMU, camera or firmware image. The ``cp-ctl-input`` and ``cp-gpioint-stage`` blocks of sony-a6700-cp.c are
compiled with the host C compiler against stubs and driven from stdin. The QEMU glue (properties, the GPIO
device, the reset-high list) is covered by source checks only. Skipped when no C compiler is found.
"""

import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SRC = (ROOT / "hw/arm/sony-a6700-cp.c").read_text(encoding="utf-8")


def block(name: str) -> str:
    start = SRC.index(f"/* test-block-begin: {name} */")
    return SRC[start:SRC.index(f"/* test-block-end: {name} */")]


HARNESS = r"""
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CP_ADC_NPORT 12
#define CP_ADC_RELEASED 0x3FF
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
@CTL@
@GPIOINT@
int main(void)
{
    char cmd[64];
    unsigned a, b, v, i;

    for (i = 0; i < CP_GPIOINT_NPIN; i++) {
        cp_gpioint_out[i] = i;
    }
    while (scanf("%63s", cmd) == 1) {
        if (!strcmp(cmd, "adc")) {
            scanf("%u %u", &a, &b);
            printf("%x\n", cp_adc_level[a][b]);
        } else if (!strcmp(cmd, "tok")) {           /* tok amax bmax vmax text */
            char t[64];
            unsigned am, bm, vm;
            scanf("%u %u %u %63s", &am, &bm, &vm, t);
            if (cp_ctl_token(t, am, bm, vm, &a, &b, &v)) {
                printf("%u %u %u\n", a, b, v);
            } else {
                printf("bad\n");
            }
        } else if (!strcmp(cmd, "reg")) {
            scanf("%u %x", &a, &b);
            cp_gpioint_reg[a] = b;
            cp_gpioint_resample();
            printf("ok\n");
        } else if (!strcmp(cmd, "pin")) {
            scanf("%u %u", &a, &b);
            cp_gpioint_in(NULL, a, b);
            printf("ok\n");
        } else if (!strcmp(cmd, "rises")) {
            scanf("%u", &a);
            printf("%d %d\n", rises[a], level[a]);
        }
    }
    return 0;
}
"""


@unittest.skipUnless(shutil.which("gcc") or shutil.which("cc"), "no C compiler")
class CpControls(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        d = Path(cls.tmp.name)
        text = HARNESS.replace("@CTL@", block("cp-ctl-input")).replace("@GPIOINT@", block("cp-gpioint-stage"))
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

    def test_adc_idle_values(self):
        want = {(0, 11): 0x200, (1, 5): 0x164, (1, 4): 0x3FF, (0, 2): 0x19A, (0, 4): 0x21A, (0, 6): 0x1FE,
                (0, 7): 0x328, (0, 8): 0x1BF, (0, 0): 0x3FF, (1, 11): 0x3FF}
        out = self.run_cmds([f"adc {u} {p}" for u, p in want])
        self.assertEqual([int(x, 16) for x in out], list(want.values()))

    def test_setter_tokens(self):
        out = self.run_cmds(["tok 2 12 1023 0.11=0x200", "tok 2 12 1023 1.5=356", "tok 2 12 1023 2.0=1",
                             "tok 2 12 1023 0.12=1", "tok 2 12 1023 0.1=1024", "tok 2 12 1023 0.1=",
                             "tok 19 32 1 17.9=0", "tok 19 32 1 17.9=2", "tok 19 32 1 19.0=1"])
        self.assertEqual(out, ["0 11 512", "1 5 356", "bad", "bad", "bad", "bad", "17 9 0", "bad", "bad"])

    def test_idle_levels_set_at_reset_give_no_edge_and_a_press_one(self):
        idle = re.search(r'#define CP_CTL_IDLE_HIGH "([^"]+)"', SRC).group(1)
        pins = sorted(int(x.split(".")[1]) for x in idle.split(",") if x.startswith("17."))
        self.assertEqual(pins, [6, 9, 10, 12, 13, 14, 18, 20, 23])
        # idle levels first, then the firmware configures falling-edge interrupts (LE set, TTS edge, OEMASK set)
        mask = sum(1 << p for p in pins)
        cmds = [f"pin {p} 1" for p in pins] + [f"reg 3 {mask:x}", f"reg 4 {mask:x}"]
        cmds += [f"rises {p}" for p in pins]
        self.assertEqual(self.run_cmds(cmds)[-len(pins):], ["0 0"] * len(pins))
        out = self.run_cmds(cmds + ["pin 9 0", "pin 9 1", "pin 9 0", "rises 9", "rises 10"])
        self.assertEqual(out[-2:], ["2 0", "0 0"])        # two presses = two pulses, a neighbour stays quiet

    def test_sources_wire_the_idle_list_and_the_setters(self):
        self.assertIn("CP_CTL_IDLE_HIGH);", SRC)
        self.assertIn("m->result[u][p] = cp_adc_level[u][p];", SRC)
        for prop in ("cp-adc-port", "cp-gpio-pin"):
            self.assertIn(f'object_class_property_add_str(oc, "{prop}"', SRC)


if __name__ == "__main__":
    unittest.main()
